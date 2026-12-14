// rtn_logtool: read rtnlog files written by rtn_recorder.
//
//   rtn_logtool info     FILE|DIR...   per file: header, clean close or recovered, chunks, time range, topics
//   rtn_logtool topics   FILE|DIR...   topics over all files: count, bytes, time range, rate
//   rtn_logtool verify   FILE|DIR...   full CRC scan; exit 0 clean, 3 truncated, 2 corrupt chunks / bad
//   header rtn_logtool export   FILE|DIR... --topic NAME --out PATH.csv   records as CSV (telemetry decoded)
//   rtn_logtool seqcheck FILE|DIR... --topic NAME [--pattern]      sequence continuity (+ payload check)
#include <sys/stat.h>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "rtn/crc32.hpp"
#include "rtn/logfile.hpp"
#include "rtn/pattern.hpp"
#include "rtn/telemetry.hpp"

using namespace rtn;

namespace {

void usage() {
  std::puts(
      "rtn_logtool info|topics|verify FILE|DIR...\n"
      "rtn_logtool export FILE|DIR... --topic NAME --out OUT.csv\n"
      "rtn_logtool seqcheck FILE|DIR... --topic NAME [--pattern]");
}

bool is_dir(const std::string& p) {
  struct stat st {};
  return ::stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

struct Opts {
  std::vector<std::string> files;
  std::string topic, out;
  bool pattern = false;
};

Opts parse(int argc, char** argv) {
  Opts o;
  for (int i = 2; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--topic" && i + 1 < argc) {
      o.topic = argv[++i];
    } else if (a == "--out" && i + 1 < argc) {
      o.out = argv[++i];
    } else if (a == "--pattern") {
      o.pattern = true;
    } else if (a.rfind("--", 0) == 0) {
      throw std::runtime_error("unknown option " + a);
    } else if (is_dir(a)) {
      for (const auto& f : logf::list_log_files(a)) o.files.push_back(f);
    } else {
      o.files.push_back(a);
    }
  }
  if (o.files.empty()) throw std::runtime_error("no log files given");
  return o;
}

double secs(std::uint64_t a, std::uint64_t b) {
  return b > a ? static_cast<double>(b - a) / 1e9 : 0.0;
}

int cmd_info(const Opts& o) {
  int rc = 0;
  for (const auto& f : o.files) {
    logf::LogReader r(f);
    const auto h = r.header();
    const logf::ScanReport s = r.scan();
    std::printf("%s\n", f.c_str());
    if (!h) {
      std::printf("  header: INVALID (%s)\n", s.error.c_str());
      rc = 2;
      continue;
    }
    std::printf("  session %016llx  file #%u  fsync=%s  chunk target %u B\n",
                static_cast<unsigned long long>(h->session_id), h->file_index, logf::to_string(h->fsync),
                h->chunk_target);
    std::printf("  %s; %u chunks ok, %u bad, %llu records, %.3f MB\n",
                s.footer_ok ? (s.footer_matches ? "closed cleanly (footer index valid)"
                                                : "footer does NOT match data")
                            : "no footer (recording was interrupted): recovered by scanning",
                s.chunks_ok, s.chunks_bad, static_cast<unsigned long long>(s.records),
                static_cast<double>(s.file_size) / 1e6);
    if (s.truncated)
      std::printf("  truncated: last %llu bytes are an incomplete chunk (dropped)\n",
                  static_cast<unsigned long long>(s.truncated_bytes));
    if (s.skipped_bytes != 0)
      std::printf("  skipped %llu corrupt bytes\n", static_cast<unsigned long long>(s.skipped_bytes));
    const double base_unix = static_cast<double>(h->created_unix_ns) / 1e9;
    const double off_first = (static_cast<double>(s.t_first) - static_cast<double>(h->created_mono_ns)) / 1e9;
    std::printf("  time range: %.3f s (from %.3f to %.3f s after file creation, unix %.3f)\n",
                secs(s.t_first, s.t_last), s.records ? off_first : 0.0,
                s.records ? off_first + secs(s.t_first, s.t_last) : 0.0, base_unix);
    for (const auto& kv : s.topics) {
      const auto& t = kv.second;
      const double d = secs(t.t_first, t.t_last);
      std::printf("  topic %-24s %-5s %10llu msgs %10.3f MB  %9.1f msg/s\n", t.def.name.c_str(),
                  logf::to_string(t.def.kind), static_cast<unsigned long long>(t.count),
                  static_cast<double>(t.bytes) / 1e6, d > 0 ? static_cast<double>(t.count - 1) / d : 0.0);
    }
    if (s.chunks_bad != 0) rc = 2;
  }
  return rc;
}

int cmd_topics(const Opts& o) {
  std::map<std::string, logf::TopicSummary> all;
  for (const auto& f : o.files) {
    logf::LogReader r(f);
    for (const auto& kv : r.scan().topics) {
      auto& t = all[kv.second.def.name];
      if (t.count == 0) {
        t.def = kv.second.def;
        t.t_first = kv.second.t_first;
      }
      t.count += kv.second.count;
      t.bytes += kv.second.bytes;
      t.t_first = std::min(t.t_first, kv.second.t_first);
      t.t_last = std::max(t.t_last, kv.second.t_last);
    }
  }
  std::printf("%-28s %-5s %12s %12s %10s\n", "topic", "kind", "messages", "MB", "seconds");
  for (const auto& kv : all) {
    std::printf("%-28s %-5s %12llu %12.3f %10.3f\n", kv.first.c_str(), logf::to_string(kv.second.def.kind),
                static_cast<unsigned long long>(kv.second.count), static_cast<double>(kv.second.bytes) / 1e6,
                secs(kv.second.t_first, kv.second.t_last));
  }
  return 0;
}

int cmd_verify(const Opts& o) {
  int rc = 0;
  for (const auto& f : o.files) {
    logf::LogReader r(f);
    const logf::ScanReport s = r.scan();
    std::printf(
        "{\"file\":\"%s\",\"header_ok\":%s,\"footer_ok\":%s,\"footer_matches\":%s,\"chunks_ok\":%u,"
        "\"chunks_bad\":%u,\"records\":%llu,\"truncated\":%s,\"truncated_bytes\":%llu,\"skipped_bytes\":%llu,"
        "\"valid_bytes\":%llu,\"file_size\":%llu}\n",
        f.c_str(), s.header_ok ? "true" : "false", s.footer_ok ? "true" : "false",
        s.footer_matches ? "true" : "false", s.chunks_ok, s.chunks_bad,
        static_cast<unsigned long long>(s.records), s.truncated ? "true" : "false",
        static_cast<unsigned long long>(s.truncated_bytes), static_cast<unsigned long long>(s.skipped_bytes),
        static_cast<unsigned long long>(s.valid_bytes), static_cast<unsigned long long>(s.file_size));
    if (!s.header_ok || s.chunks_bad != 0) {
      rc = 2;
    } else if (s.truncated && rc == 0) {
      rc = 3;
    }
  }
  return rc;
}

int cmd_export(const Opts& o) {
  if (o.topic.empty() || o.out.empty()) throw std::runtime_error("export needs --topic and --out");
  std::ofstream out(o.out);
  out << "file_index,t_recv_ns,t_unix_ns,t_pub_ns,seq,len,crc32,x,y,z,yaw,vx,vy,wz,battery_mv,status\n";
  std::uint64_t n = 0;
  for (const auto& f : o.files) {
    logf::LogReader r(f);
    const auto h = r.header();
    if (!h) continue;
    r.scan([&](const logf::TopicDef& d, const logf::Record& rec) {
      if (d.name != o.topic) return;
      const std::uint64_t t_unix = h->created_unix_ns + (rec.t_recv_ns - h->created_mono_ns);
      char line[512];
      int k = std::snprintf(line, sizeof line, "%u,%llu,%llu,%llu,%llu,%u,%08x", h->file_index,
                            static_cast<unsigned long long>(rec.t_recv_ns),
                            static_cast<unsigned long long>(t_unix),
                            static_cast<unsigned long long>(rec.t_pub_ns),
                            static_cast<unsigned long long>(rec.seq), rec.len, crc32(rec.data, rec.len));
      if (auto s = decode_telemetry(rec.data, rec.len)) {
        k += std::snprintf(line + k, sizeof line - static_cast<std::size_t>(k), ",%g,%g,%g,%g,%g,%g,%g,%u,%u",
                           static_cast<double>(s->x), static_cast<double>(s->y), static_cast<double>(s->z),
                           static_cast<double>(s->yaw), static_cast<double>(s->vx),
                           static_cast<double>(s->vy), static_cast<double>(s->wz), s->battery_mv, s->status);
      } else {
        k += std::snprintf(line + k, sizeof line - static_cast<std::size_t>(k), ",,,,,,,,,");
      }
      out << line << "\n";
      ++n;
    });
  }
  std::printf("exported %llu records of %s to %s\n", static_cast<unsigned long long>(n), o.topic.c_str(),
              o.out.c_str());
  return n > 0 ? 0 : 1;
}

int cmd_seqcheck(const Opts& o) {
  if (o.topic.empty()) throw std::runtime_error("seqcheck needs --topic");
  std::uint64_t count = 0, first = 0, last = 0, gaps = 0, missing = 0, dups_or_back = 0, pattern_bad = 0;
  std::uint64_t chunks_bad = 0, truncated_files = 0, truncated_bytes = 0;
  bool have = false;
  for (const auto& f : o.files) {
    logf::LogReader r(f);
    const logf::ScanReport s = r.scan([&](const logf::TopicDef& d, const logf::Record& rec) {
      if (d.name != o.topic) return;
      if (o.pattern && !check_pattern(rec.data, rec.len, rec.seq)) ++pattern_bad;
      if (!have) {
        first = last = rec.seq;
        have = true;
      } else if (rec.seq == last + 1) {
        last = rec.seq;
      } else if (rec.seq > last + 1) {
        ++gaps;
        missing += rec.seq - last - 1;
        last = rec.seq;
      } else {
        ++dups_or_back;
      }
      ++count;
    });
    chunks_bad += s.chunks_bad;
    if (s.truncated) {
      ++truncated_files;
      truncated_bytes += s.truncated_bytes;
    }
  }
  std::printf(
      "{\"topic\":\"%s\",\"records\":%llu,\"first_seq\":%llu,\"last_seq\":%llu,\"gaps\":%llu,\"missing\":%"
      "llu,"
      "\"out_of_order\":%llu,\"pattern_errors\":%llu,\"chunks_bad\":%llu,\"truncated_files\":%llu,"
      "\"truncated_bytes\":%llu}\n",
      o.topic.c_str(), static_cast<unsigned long long>(count), static_cast<unsigned long long>(first),
      static_cast<unsigned long long>(last), static_cast<unsigned long long>(gaps),
      static_cast<unsigned long long>(missing), static_cast<unsigned long long>(dups_or_back),
      static_cast<unsigned long long>(pattern_bad), static_cast<unsigned long long>(chunks_bad),
      static_cast<unsigned long long>(truncated_files), static_cast<unsigned long long>(truncated_bytes));
  return (gaps == 0 && dups_or_back == 0 && pattern_bad == 0 && chunks_bad == 0) ? 0 : 2;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2 || std::string(argv[1]) == "-h" || std::string(argv[1]) == "--help") {
    usage();
    return argc < 2 ? 1 : 0;
  }
  try {
    const std::string cmd = argv[1];
    const Opts o = parse(argc, argv);
    if (cmd == "info") return cmd_info(o);
    if (cmd == "topics") return cmd_topics(o);
    if (cmd == "verify") return cmd_verify(o);
    if (cmd == "export") return cmd_export(o);
    if (cmd == "seqcheck") return cmd_seqcheck(o);
    usage();
    return 1;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "rtn_logtool: %s\n", e.what());
    return 1;
  }
}
