// rtn_recorder_crashtest: kill -9 the recorder mid-write, many times, and
// check what the reader recovers.
//
// Each iteration: this process publishes pattern messages on a fresh Spsc
// shared-memory topic at --rate; a real rtn_recorder process (fork + exec)
// records the topic; after a random delay the recorder gets SIGKILL. Right
// after the kill, the topic's read position says exactly how many messages
// the recorder had taken out of the ring ("consumed"). The log files are then
// scanned: every complete chunk must verify, the recovered sequence must be
// 0..N-1 without holes, every payload must match its pattern, and the
// messages lost inside the recorder (consumed - recovered) are compared with
// the size of one chunk.
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "args.hpp"
#include "rtn/logfile.hpp"
#include "rtn/pattern.hpp"
#include "rtn/shm.hpp"
#include "rtn/stats.hpp"

using namespace rtn;

namespace {

std::string self_dir() {
  char buf[4096];
  const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof buf - 1);
  if (n <= 0) return ".";
  std::string p(buf, static_cast<std::size_t>(n));
  return p.substr(0, p.rfind('/'));
}

void rm_rf(const std::string& dir) {
  for (const auto& f : logf::list_log_files(dir)) ::unlink(f.c_str());
  ::rmdir(dir.c_str());
}

bool has_subscriber(const std::string& topic) {
  for (const auto& t : shm::list_topics()) {
    if (t.topic == topic && t.subscribers > 0) return true;
  }
  return false;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    const tools::Args a(argc, argv, {"keep"});
    if (a.help()) {
      std::puts(
          "rtn_recorder_crashtest --iters 50 --dir DIR [--rate 20000] [--size 200] [--chunk-kb 64]\n"
          "  [--chunk-ms 50] [--rotate-mb 2] [--fsync none|close|chunk|interval] [--min-ms 200] [--max-ms "
          "1500]\n"
          "  [--seed 1] [--csv PATH] [--keep]");
      return 0;
    }
    const int iters = static_cast<int>(a.num("iters", 50));
    const std::string dir = a.str("dir", "crashtest");
    const double rate = a.real("rate", 20000);
    const auto size = static_cast<std::size_t>(a.num("size", 200));
    const long chunk_kb = static_cast<long>(a.num("chunk-kb", 64));
    const long chunk_ms = static_cast<long>(a.num("chunk-ms", 50));
    const long rotate_mb = static_cast<long>(a.num("rotate-mb", 2));
    const std::string fsync = a.str("fsync", "none");
    const int min_ms = static_cast<int>(a.num("min-ms", 200));
    const int max_ms = static_cast<int>(a.num("max-ms", 1500));
    const auto seed = static_cast<unsigned>(a.num("seed", 1));
    const std::string csv = a.str("csv", "");
    const bool keep = a.flag("keep");
    a.check_unknown();

    ::mkdir(dir.c_str(), 0755);
    const std::string recorder = self_dir() + "/rtn_recorder";
    std::mt19937 rng(seed);
    std::uniform_int_distribution<int> kill_after(min_ms, max_ms);
    // Records that fit in one chunk (the chunk is sealed at chunk_kb of record bytes).
    const std::uint64_t per_chunk =
        (static_cast<std::uint64_t>(chunk_kb) * 1024 + (size + logf::kRecordHeaderSize) - 1) /
        (size + logf::kRecordHeaderSize);

    std::ofstream out;
    if (!csv.empty()) {
      out.open(csv);
      out << "iter,kill_after_ms,published,ring_backlog,consumed,recovered,lost_in_recorder,lost_ms,"
             "records_per_chunk,within_one_chunk,files,clean_files,truncated_files,truncated_bytes,chunks_ok,"
             "chunks_bad,gaps,pattern_errors,first_seq,recovery_ok\n";
    }
    int ok_runs = 0, within = 0;
    std::vector<std::uint8_t> buf(size);
    for (int it = 0; it < iters; ++it) {
      const std::string topic = "crash_" + std::to_string(::getpid()) + "_" + std::to_string(it);
      const std::string idir = dir + "/iter_" + std::to_string(it);
      ::mkdir(idir.c_str(), 0755);
      shm::TopicConfig cfg;
      cfg.kind = shm::RingKind::Spsc;
      cfg.slot_count = 4096;
      cfg.slot_payload = static_cast<std::uint32_t>(size);
      shm::ShmPublisher pub(topic, cfg);

      const pid_t child = ::fork();
      if (child == 0) {
        const std::string ck = std::to_string(chunk_kb), cm = std::to_string(chunk_ms),
                          rm = std::to_string(rotate_mb);
        const int devnull = ::open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
          ::dup2(devnull, 1);
          ::dup2(devnull, 2);
        }
        ::execl(recorder.c_str(), recorder.c_str(), "--dir", idir.c_str(), "--shm", topic.c_str(),
                "--chunk-kb", ck.c_str(), "--chunk-ms", cm.c_str(), "--rotate-mb", rm.c_str(), "--fsync",
                fsync.c_str(), static_cast<char*>(nullptr));
        ::_exit(127);
      }
      const std::uint64_t wait_until = mono_ns() + std::uint64_t{5'000'000'000};
      while (!has_subscriber(topic) && mono_ns() < wait_until)
        std::this_thread::sleep_for(std::chrono::milliseconds(2));

      const int run_ms = kill_after(rng);
      const std::uint64_t t0 = mono_ns();
      const std::uint64_t kill_at = t0 + static_cast<std::uint64_t>(run_ms) * std::uint64_t{1'000'000};
      const double period = 1e9 / rate;
      std::uint64_t sent = 0;
      for (;;) {
        const std::uint64_t now = mono_ns();
        if (now >= kill_at) break;
        const auto due = t0 + static_cast<std::uint64_t>(static_cast<double>(sent) * period);
        if (now < due) {
          if (due - now > 200'000) std::this_thread::sleep_for(std::chrono::nanoseconds(due - now - 100'000));
          continue;
        }
        fill_pattern(buf.data(), buf.size(), pub.next_seq());
        if (pub.publish(buf, 0) == shm::PublishResult::Ok) ++sent;
      }
      ::kill(child, SIGKILL);
      int status = 0;
      ::waitpid(child, &status, 0);
      const std::uint64_t published = pub.next_seq();
      const std::uint64_t backlog = pub.backlog();  // one slot per message
      const std::uint64_t consumed = published - backlog;

      std::uint64_t recovered = 0, gaps = 0, pattern_bad = 0, first = UINT64_MAX, expect = 0, trunc_bytes = 0;
      std::uint32_t chunks_ok = 0, chunks_bad = 0;
      int files = 0, clean = 0, truncated = 0;
      const std::string name = "shm:" + topic;
      for (const auto& f : logf::list_log_files(idir)) {
        ++files;
        logf::LogReader r(f);
        const logf::ScanReport s = r.scan([&](const logf::TopicDef& d, const logf::Record& rec) {
          if (d.name != name) return;
          if (first == UINT64_MAX) first = rec.seq;
          if (rec.seq != expect) ++gaps;
          expect = rec.seq + 1;
          if (!check_pattern(rec.data, rec.len, rec.seq)) ++pattern_bad;
          ++recovered;
        });
        chunks_ok += s.chunks_ok;
        chunks_bad += s.chunks_bad;
        if (s.footer_ok) ++clean;
        if (s.truncated) {
          ++truncated;
          trunc_bytes += s.truncated_bytes;
        }
      }
      const std::uint64_t lost = consumed > recovered ? consumed - recovered : 0;
      const bool rec_ok = gaps == 0 && pattern_bad == 0 && chunks_bad == 0 &&
                          (recovered == 0 || first == 0) && recovered <= consumed;
      const bool in_chunk = lost <= per_chunk;
      ok_runs += rec_ok ? 1 : 0;
      within += in_chunk ? 1 : 0;
      char row[512];
      std::snprintf(row, sizeof row,
                    "%d,%d,%llu,%llu,%llu,%llu,%llu,%.2f,%llu,%d,%d,%d,%d,%llu,%u,%u,%llu,%llu,%lld,%d", it,
                    run_ms, static_cast<unsigned long long>(published),
                    static_cast<unsigned long long>(backlog), static_cast<unsigned long long>(consumed),
                    static_cast<unsigned long long>(recovered), static_cast<unsigned long long>(lost),
                    static_cast<double>(lost) / rate * 1000.0, static_cast<unsigned long long>(per_chunk),
                    in_chunk ? 1 : 0, files, clean, truncated, static_cast<unsigned long long>(trunc_bytes),
                    chunks_ok, chunks_bad, static_cast<unsigned long long>(gaps),
                    static_cast<unsigned long long>(pattern_bad),
                    first == UINT64_MAX ? -1LL : static_cast<long long>(first), rec_ok ? 1 : 0);
      std::printf("%s\n", row);
      std::fflush(stdout);
      if (out.is_open()) out << row << "\n";
      if (!keep) rm_rf(idir);
    }
    std::printf("recovery ok in %d/%d runs; loss within one chunk (%llu records) in %d/%d runs\n", ok_runs,
                iters, static_cast<unsigned long long>(per_chunk), within, iters);
    if (!keep) ::rmdir(dir.c_str());
    return ok_runs == iters ? 0 : 2;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "rtn_recorder_crashtest: %s\n", e.what());
    return 1;
  }
}
