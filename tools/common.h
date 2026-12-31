// Shared helpers for the test harness (jfs_tools).
#pragma once

#include <chrono>
#include <cstdint>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "device.h"
#include "fs.h"
#include "fsck.h"
#include "shell.h"

namespace tools {

using namespace jfs;

inline double nowMs() {
  using namespace std::chrono;
  return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

// Small deterministic random generator (xorshift64*), independent of the C++ library.
struct Rng {
  uint64_t s;
  explicit Rng(uint64_t seed) : s(seed * 0x9E3779B97F4A7C15ULL + 0x2545F4914F6CDD1DULL) {
    if (s == 0) s = 1;
  }
  uint64_t next() {
    s ^= s >> 12;
    s ^= s << 25;
    s ^= s >> 27;
    return s * 0x2545F4914F6CDD1DULL;
  }
  uint64_t below(uint64_t n) { return n ? next() % n : 0; }
  bool chance(int percent) { return static_cast<int>(below(100)) < percent; }
};

// One file system operation of a workload.
struct Op {
  std::string name;
  std::function<void(FileSystem&)> run;
  bool expectFail = false;  // the operation must fail cleanly (e.g. "no space") without any change
};

struct Workload {
  std::string name;
  uint32_t blocks = 1024;
  uint32_t ninodes = 0;
  std::vector<Op> setup;   // applied first, not crash-tested
  std::vector<Op> tested;  // each of these is crash-tested at every write position
};

Workload mainWorkload();
Workload dirGrowthWorkload();
Workload nearFullWorkload();

// A tiny CSV writer.
class Csv {
 public:
  Csv(const std::string& path, const std::vector<std::string>& header) : f_(path) {
    if (!f_) throw std::runtime_error("cannot write " + path);
    row(header);
  }
  void row(const std::vector<std::string>& cols) {
    for (size_t i = 0; i < cols.size(); ++i) f_ << (i ? "," : "") << cols[i];
    f_ << "\n";
  }

 private:
  std::ofstream f_;
};

inline std::string num(double v, int prec = 3) {
  std::ostringstream os;
  os.precision(prec);
  os << std::fixed << v;
  return os.str();
}

struct Options {
  std::string outDir = "results";
  bool quick = false;
  int seeds = 0;        // 0 = default for the sub-command
  int iterations = 0;
  int threads = 4;
  std::string scriptsDir = "tests/scripts";
  std::string mode = "both";
  std::string workload = "all";
};

// sub-commands
int runScripts(const Options& o);
int runSweeps(const Options& o);
int runRecoverySweeps(const Options& o);
int runFuzz(const Options& o);
int runStress(const Options& o);
int runBench(const Options& o);

}  // namespace tools
