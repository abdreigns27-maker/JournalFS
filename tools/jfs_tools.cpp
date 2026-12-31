// jfs_tools - the test and benchmark harness of JournalFS.
//
//   jfs_tools scripts   [--scripts DIR]        run every tests/scripts/*.jfs in both modes
//   jfs_tools sweep     [--workload W] [--seeds N]   exhaustive crash sweeps
//   jfs_tools recovery                         crashes during recovery (up to three nested failures)
//   jfs_tools fuzz      [--seeds N] [--iterations N]
//   jfs_tools stress    [--threads N] [--iterations N]
//   jfs_tools bench
//   jfs_tools all       [--quick] [--out DIR]  everything above, results written to DIR
#include <algorithm>
#include <filesystem>
#include <iostream>
#include <streambuf>

#include "common.h"

using namespace tools;

namespace tools {

int runScripts(const Options& o) {
  std::vector<std::string> files;
  for (auto& e : std::filesystem::directory_iterator(o.scriptsDir))
    if (e.path().extension() == ".jfs") files.push_back(e.path().string());
  std::sort(files.begin(), files.end());
  if (files.empty()) {
    std::cerr << "no scripts found in " << o.scriptsDir << "\n";
    return 2;
  }
  Csv csv(o.outDir + "/scripts_results.csv", {"script", "journal", "no_journal"});
  int failed = 0;
  std::cout << "\nSCRIPTS\n";
  for (auto& f : files) {
    std::string name = std::filesystem::path(f).filename().string();
    std::string res[2];
    for (int j = 1; j >= 0; --j) {
      std::ostringstream os;
      Shell sh(os);
      auto dev = BlockDevice::memory(2048);
      FileSystem::mkfs(*dev);
      sh.attach(std::move(dev));
      sh.setDefaultJournal(j == 1);
      sh.setEchoCommands(true);
      int fails = 0;
      try {
        fails = sh.runFile(f);
      } catch (const std::exception& e) {
        os << "exception: " << e.what() << "\n";
        fails = 1;
      }
      // a script whose lines are all restricted to the other mode checks nothing here
      res[j == 1 ? 0 : 1] = fails != 0 ? "FAIL" : sh.expectationsRun() == 0 ? "n/a" : "pass (" + std::to_string(sh.expectationsRun()) + " checks)";
      if (fails) {
        ++failed;
        std::cout << "---- transcript of " << name << " (journal " << (j ? "on" : "off") << ") ----\n" << os.str();
      }
    }
    std::cout << "  " << std::left << std::setw(46) << name << "journal: " << std::setw(18) << res[0] << " no journal: " << res[1] << "\n";
    csv.row({name, res[0], res[1]});
  }
  std::cout << (failed == 0 ? "SCRIPTS RESULT: PASS\n" : "SCRIPTS RESULT: FAIL\n");
  return failed == 0 ? 0 : 1;
}

}  // namespace tools

namespace {

// Copies everything written to cout into a second stream too.
class Tee : public std::streambuf {
 public:
  Tee(std::streambuf* a, std::streambuf* b) : a_(a), b_(b) {}

 protected:
  int overflow(int c) override {
    if (c == EOF) return !EOF;
    int r1 = a_->sputc(static_cast<char>(c)), r2 = b_->sputc(static_cast<char>(c));
    return (r1 == EOF || r2 == EOF) ? EOF : c;
  }
  int sync() override {
    int r1 = a_->pubsync(), r2 = b_->pubsync();
    return (r1 == 0 && r2 == 0) ? 0 : -1;
  }

 private:
  std::streambuf *a_, *b_;
};

void usage() {
  std::cout << "usage: jfs_tools <scripts|sweep|recovery|fuzz|stress|bench|all> [--quick] [--out DIR] [--scripts DIR]\n"
               "                [--workload main|dirgrow|nearfull|all] [--seeds N] [--iterations N] [--threads N]\n";
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    usage();
    return 2;
  }
  std::string cmd = argv[1];
  Options o;
  for (int i = 2; i < argc; ++i) {
    std::string a = argv[i];
    auto next = [&]() -> std::string {
      if (i + 1 >= argc) {
        std::cerr << "missing value for " << a << "\n";
        std::exit(2);
      }
      return argv[++i];
    };
    if (a == "--quick") o.quick = true;
    else if (a == "--out") o.outDir = next();
    else if (a == "--scripts") o.scriptsDir = next();
    else if (a == "--workload") o.workload = next();
    else if (a == "--seeds") o.seeds = std::stoi(next());
    else if (a == "--iterations") o.iterations = std::stoi(next());
    else if (a == "--threads") o.threads = std::stoi(next());
    else {
      std::cerr << "unknown option " << a << "\n";
      usage();
      return 2;
    }
  }
  std::filesystem::create_directories(o.outDir);
  try {
    if (cmd == "scripts") return runScripts(o);
    if (cmd == "sweep") return runSweeps(o);
    if (cmd == "recovery") return runRecoverySweeps(o);
    if (cmd == "fuzz") return runFuzz(o);
    if (cmd == "stress") return runStress(o);
    if (cmd == "bench") return runBench(o);
    if (cmd == "all") {
      std::ofstream log(o.outDir + "/full_test_log.txt");
      Tee tee(std::cout.rdbuf(), log.rdbuf());
      // cout must get its own buffer back before the Tee goes away, whatever happens
      struct Restore {
        std::streambuf* old;
        ~Restore() { std::cout.rdbuf(old); }
      } restore{std::cout.rdbuf(&tee)};
      struct Stage {
        const char* name;
        int (*fn)(const Options&);
      };
      Stage stages[] = {{"scripts", runScripts}, {"crash sweeps", runSweeps}, {"crash during recovery", runRecoverySweeps},
                        {"fuzz", runFuzz},       {"stress", runStress},       {"benchmarks", runBench}};
      int bad = 0;
      std::vector<std::pair<std::string, int>> results;
      for (auto& s : stages) {
        std::cout << "\n==================== " << s.name << " ====================\n";
        double t0 = nowMs();
        int rc = 1;
        try {
          rc = s.fn(o);
        } catch (const std::exception& e) {
          std::cout << "stage aborted: " << e.what() << "\n";
        }
        results.emplace_back(std::string(s.name) + " (" + num((nowMs() - t0) / 1000, 1) + " s)", rc);
        if (rc != 0) ++bad;
      }
      std::cout << "\n==================== SUMMARY ====================\n";
      for (auto& r : results) std::cout << "  " << (r.second == 0 ? "PASS  " : "FAIL  ") << r.first << "\n";
      std::cout << (bad == 0 ? "ALL TEST STAGES PASSED\n" : "SOME TEST STAGES FAILED\n");
      return bad == 0 ? 0 : 1;
    }
  } catch (const std::exception& e) {
    std::cerr << "jfs_tools: " << e.what() << "\n";
    return 1;
  }
  usage();
  return 2;
}
