// Minimal "--key value" / "--flag" command-line parser shared by the tools.
#pragma once

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <set>
#include <stdexcept>
#include <string>

namespace rtn::tools {

class Args {
 public:
  Args(int argc, char** argv, std::set<std::string> flags = {}) : flags_(std::move(flags)) {
    for (int i = 1; i < argc; ++i) {
      std::string k = argv[i];
      if (k == "-h" || k == "--help") {
        help_ = true;
        continue;
      }
      if (k.rfind("--", 0) != 0) throw std::runtime_error("unexpected argument: " + k);
      k = k.substr(2);
      const auto eq = k.find('=');
      if (eq != std::string::npos) {
        kv_[k.substr(0, eq)] = k.substr(eq + 1);
      } else if (flags_.count(k) != 0) {
        kv_[k] = "1";
      } else {
        if (i + 1 >= argc) throw std::runtime_error("missing value for --" + k);
        kv_[k] = argv[++i];
      }
    }
  }
  bool help() const { return help_; }
  bool has(const std::string& k) const { return kv_.count(k) != 0; }
  std::string str(const std::string& k, const std::string& dflt) const {
    used_.insert(k);
    auto it = kv_.find(k);
    return it == kv_.end() ? dflt : it->second;
  }
  long long num(const std::string& k, long long dflt) const {
    used_.insert(k);
    auto it = kv_.find(k);
    return it == kv_.end() ? dflt : std::stoll(it->second);
  }
  double real(const std::string& k, double dflt) const {
    used_.insert(k);
    auto it = kv_.find(k);
    return it == kv_.end() ? dflt : std::stod(it->second);
  }
  bool flag(const std::string& k) const {
    used_.insert(k);
    auto it = kv_.find(k);
    return it != kv_.end() && it->second != "0" && it->second != "false";
  }
  /// Call after reading every option: rejects typos such as --clinets.
  void check_unknown() const {
    for (const auto& kv : kv_) {
      if (used_.count(kv.first) == 0) throw std::runtime_error("unknown option --" + kv.first);
    }
  }

 private:
  std::set<std::string> flags_;
  std::map<std::string, std::string> kv_;
  mutable std::set<std::string> used_;
  bool help_ = false;
};

}  // namespace rtn::tools
