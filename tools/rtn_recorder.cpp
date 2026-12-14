// rtn_recorder: on-robot data logger. Subscribes to shared-memory topics and/or
// a UDP telemetry port and writes chunked, CRC-protected rtnlog files.
//
//   rtn_recorder --dir logs --shm imu,camera_meta --udp 47500 --duration 60
//
// Ctrl-C / SIGTERM: stop capture, write what is buffered, write the footer.
// SIGKILL: the files stay readable up to the last complete chunk
// (rtn_logtool verify reports the truncation).
#include <signal.h>
#include <sys/resource.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <memory>
#include <sstream>
#include <thread>
#include <vector>

#include "args.hpp"
#include "rtn/recorder.hpp"
#include "rtn/stats.hpp"

using namespace rtn;

namespace {

std::atomic<bool> g_stop{false};
void on_signal(int) {
  g_stop = true;
}

void usage() {
  std::puts(
      "rtn_recorder --dir DIR [--prefix rec] [--shm T1,T2] [--udp PORT] [--udp-bind 0.0.0.0]\n"
      "  [--duration S (0 = until Ctrl-C)] [--chunk-kb 1024] [--chunk-ms 100] [--max-pending 16] "
      "[--backpressure]\n"
      "  [--rotate-mb 256] [--rotate-s 0] [--max-files 0]\n"
      "  [--fsync none|close|chunk|interval] [--fsync-ms 1000]\n"
      "  [--wait futex|busypoll|hybrid (futex)] [--open-timeout-ms 5000] [--json PATH]\n"
      "Prints a JSON summary (records, MB/s, CPU) on exit.");
}

std::vector<std::string> split(const std::string& s) {
  std::vector<std::string> out;
  std::stringstream ss(s);
  std::string item;
  while (std::getline(ss, item, ',')) {
    if (!item.empty()) out.push_back(item);
  }
  return out;
}

double cpu_seconds(int who, double* user, double* sys) {
  rusage ru{};
  ::getrusage(who, &ru);
  *user = static_cast<double>(ru.ru_utime.tv_sec) + static_cast<double>(ru.ru_utime.tv_usec) / 1e6;
  *sys = static_cast<double>(ru.ru_stime.tv_sec) + static_cast<double>(ru.ru_stime.tv_usec) / 1e6;
  return *user + *sys;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    const tools::Args a(argc, argv, {"backpressure"});
    if (a.help()) {
      usage();
      return 0;
    }
    logf::RecorderConfig cfg;
    cfg.writer.dir = a.str("dir", ".");
    cfg.writer.prefix = a.str("prefix", "rec");
    const auto shm_topics = split(a.str("shm", ""));
    const auto udp_port = static_cast<std::uint16_t>(a.num("udp", 0));
    const std::string udp_bind = a.str("udp-bind", "0.0.0.0");
    const double duration = a.real("duration", 0);
    cfg.chunk_bytes = static_cast<std::size_t>(a.num("chunk-kb", 1024)) * 1024;
    cfg.chunk_max_age_ns = static_cast<std::uint64_t>(a.num("chunk-ms", 100)) * std::uint64_t{1'000'000};
    cfg.max_pending_chunks = static_cast<std::size_t>(a.num("max-pending", 16));
    cfg.backpressure = a.flag("backpressure");
    cfg.writer.chunk_target = static_cast<std::uint32_t>(cfg.chunk_bytes);
    cfg.writer.rotate_bytes = static_cast<std::uint64_t>(a.num("rotate-mb", 256)) << 20;
    cfg.writer.rotate_ns = static_cast<std::uint64_t>(a.real("rotate-s", 0) * 1e9);
    cfg.writer.max_files = static_cast<std::size_t>(a.num("max-files", 0));
    const auto pol = logf::parse_fsync_policy(a.str("fsync", "close"));
    if (!pol) throw std::runtime_error("--fsync must be none, close, chunk or interval");
    cfg.writer.fsync = *pol;
    cfg.writer.fsync_interval_ns =
        static_cast<std::uint64_t>(a.num("fsync-ms", 1000)) * std::uint64_t{1'000'000};
    const std::string wait = a.str("wait", "futex");
    shm::WaitConfig w;
    w.mode = wait == "futex" ? shm::WaitMode::Futex
                             : (wait == "busypoll" ? shm::WaitMode::BusyPoll : shm::WaitMode::Hybrid);
    const int open_timeout_ms = static_cast<int>(a.num("open-timeout-ms", 5000));
    const std::string json_path = a.str("json", "");
    a.check_unknown();
    if (shm_topics.empty() && udp_port == 0)
      throw std::runtime_error("nothing to record: give --shm and/or --udp");

    struct sigaction sa {};
    sa.sa_handler = on_signal;
    ::sigaction(SIGINT, &sa, nullptr);
    ::sigaction(SIGTERM, &sa, nullptr);

    logf::Recorder rec(cfg);
    std::vector<std::unique_ptr<logf::ShmCapture>> shm_caps;
    shm_caps.reserve(shm_topics.size());
    for (const auto& t : shm_topics)
      shm_caps.push_back(std::make_unique<logf::ShmCapture>(rec, t, w, open_timeout_ms));
    std::unique_ptr<logf::UdpCapture> udp_cap;
    if (udp_port != 0) udp_cap = std::make_unique<logf::UdpCapture>(rec, udp_bind, udp_port);

    double u0 = 0, s0 = 0;
    cpu_seconds(RUSAGE_SELF, &u0, &s0);
    const std::uint64_t t0 = mono_ns();
    rec.start();
    for (auto& c : shm_caps) c->start();
    if (udp_cap) udp_cap->start();
    std::fprintf(stderr, "rtn_recorder: session %016llx recording to %s\n",
                 static_cast<unsigned long long>(rec.session_id()), cfg.writer.dir.c_str());

    const std::uint64_t end = duration > 0 ? t0 + static_cast<std::uint64_t>(duration * 1e9) : UINT64_MAX;
    while (!g_stop && mono_ns() < end) std::this_thread::sleep_for(std::chrono::milliseconds(10));

    for (auto& c : shm_caps) c->stop();
    if (udp_cap) udp_cap->stop();
    const std::uint64_t t_capture_end = mono_ns();
    rec.stop();
    const std::uint64_t t1 = mono_ns();
    double u1 = 0, s1 = 0;
    cpu_seconds(RUSAGE_SELF, &u1, &s1);

    const logf::RecorderStats st = rec.stats();
    const double secs = static_cast<double>(t_capture_end - t0) / 1e9;
    const double wall = static_cast<double>(t1 - t0) / 1e9;
    std::uint64_t shm_lost = 0;
    for (auto& c : shm_caps) shm_lost += c->stats().lost;
    char buf[1400];
    std::snprintf(
        buf, sizeof buf,
        "{\"session\":\"%016llx\",\"capture_s\":%.3f,\"wall_s\":%.3f,\"records\":%llu,\"payload_mb\":%.3f,"
        "\"file_mb\":%.3f,\"msgs_per_s\":%.1f,\"payload_mb_per_s\":%.2f,\"file_mb_per_s\":%.2f,"
        "\"dropped\":%llu,\"shm_lost\":%llu,\"udp_datagrams\":%llu,\"chunks\":%llu,\"files\":%llu,"
        "\"files_deleted\":%llu,\"fsyncs\":%llu,\"fsync_ms_avg\":%.3f,\"fsync_ms_max\":%.3f,"
        "\"write_ms_max\":%.3f,\"max_pending\":%llu,\"cpu_user_s\":%.3f,\"cpu_sys_s\":%.3f,\"cpu_pct\":%.1f,"
        "\"failed\":%s,\"fsync\":\"%s\"}",
        static_cast<unsigned long long>(rec.session_id()), secs, wall,
        static_cast<unsigned long long>(st.records), static_cast<double>(st.bytes_in) / 1e6,
        static_cast<double>(st.writer.bytes) / 1e6, static_cast<double>(st.records) / secs,
        static_cast<double>(st.bytes_in) / 1e6 / secs, static_cast<double>(st.writer.bytes) / 1e6 / secs,
        static_cast<unsigned long long>(st.dropped), static_cast<unsigned long long>(shm_lost),
        static_cast<unsigned long long>(udp_cap ? udp_cap->datagrams() : 0),
        static_cast<unsigned long long>(st.writer.chunks), static_cast<unsigned long long>(st.writer.files),
        static_cast<unsigned long long>(st.writer.files_deleted),
        static_cast<unsigned long long>(st.writer.fsyncs),
        st.writer.fsyncs
            ? static_cast<double>(st.writer.fsync_ns_total) / 1e6 / static_cast<double>(st.writer.fsyncs)
            : 0.0,
        static_cast<double>(st.writer.fsync_ns_max) / 1e6, static_cast<double>(st.writer.write_ns_max) / 1e6,
        static_cast<unsigned long long>(st.max_pending), u1 - u0, s1 - s0,
        100.0 * ((u1 - u0) + (s1 - s0)) / wall, st.failed ? "true" : "false",
        logf::to_string(cfg.writer.fsync));
    std::puts(buf);
    if (!json_path.empty()) std::ofstream(json_path) << buf << "\n";
    if (st.failed) std::fprintf(stderr, "rtn_recorder: writer failed: %s\n", st.error.c_str());
    return st.failed ? 2 : 0;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "rtn_recorder: %s\n", e.what());
    return 1;
  }
}
