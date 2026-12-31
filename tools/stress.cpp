// Multi-threaded stress test. Several threads work on the same mounted file system at the
// same time (each in its own directory, plus a shared directory). The file system serialises
// operations with one global lock, so the results must be exactly those of a sequential run:
// every thread's subtree must equal that thread's model, and fsck must be clean afterwards.
// Run it under ThreadSanitizer (make tsan) to prove the absence of data races.
#include <atomic>
#include <mutex>
#include <set>
#include <thread>

#include "model.h"

namespace tools {

int runStress(const Options& o) {
  const int threads = o.threads > 0 ? o.threads : 4;
  const int iters = o.iterations > 0 ? o.iterations : (o.quick ? 150 : 600);
  auto dev = BlockDevice::memory(4096);
  FileSystem::mkfs(*dev, 1024);
  FileSystem fs(*dev);
  fs.mount();
  fs.mkdir("/shared");
  for (int t = 0; t < threads; ++t) fs.mkdir("/t" + std::to_string(t));

  struct Worker {
    Model model;
    std::map<std::string, std::string> shared;  // names in /shared created by this thread -> content
    uint64_t ops = 0, ok = 0, rejected = 0, full = 0;
    std::string failure;
  };
  std::vector<Worker> workers(threads);
  for (auto& w : workers) w.model.root.kids.clear();

  auto body = [&](int t) {
    Worker& w = workers[t];
    Rng rng(1000 + t);
    const std::string prefix = "/t" + std::to_string(t);
    try {
      for (int step = 0; step < iters && w.failure.empty(); ++step) {
        Planned p = planOp(w.model, rng, 25);
        Model next = w.model;
        bool expectOk = modelApply(next, p);
        ++w.ops;
        try {
          fsApply(fs, p, prefix);
          if (!expectOk) {
            w.failure = "step " + std::to_string(step) + " [" + p.describe() + "] succeeded but must fail";
            break;
          }
          w.model = next;
          ++w.ok;
        } catch (const FsError& e) {
          if (isResourceError(e.what())) ++w.full;
          else if (expectOk) {
            w.failure = "step " + std::to_string(step) + " [" + p.describe() + "] failed: " + e.what();
            break;
          } else ++w.rejected;
        }
        if (step % 5 == 0) {  // shared directory traffic
          if (rng.chance(65) || w.shared.empty()) {
            std::string name = "t" + std::to_string(t) + "_" + std::to_string(step);
            std::string data = generateData(rng.below(6000), rng.next());
            try {
              fs.writeFile("/shared/" + name, data);
              w.shared[name] = data;
            } catch (const FsError& e) {
              if (!isResourceError(e.what())) w.failure = std::string("shared write failed: ") + e.what();
            }
          } else {
            auto it = w.shared.begin();
            std::advance(it, rng.below(w.shared.size()));
            if (fs.readFile("/shared/" + it->first) != it->second) {
              w.failure = "shared file " + it->first + " has wrong content";
              break;
            }
            fs.removeFile("/shared/" + it->first);
            w.shared.erase(it);
          }
        }
        if (step % 20 == 0) {  // read-back of a random file
          std::vector<std::pair<std::string, bool>> all;
          w.model.paths(w.model.root, "", all);
          if (!all.empty()) {
            auto& pr = all[rng.below(all.size())];
            if (!pr.second) {
              std::vector<std::string> c = Model::split(pr.first);
              Node* n = w.model.find(c, c.size());
              if (n && fs.readFile(prefix + pr.first) != n->data) {
                w.failure = "read-back mismatch in " + pr.first;
                break;
              }
            }
          }
        }
      }
    } catch (const std::exception& e) {
      w.failure = std::string("unexpected exception: ") + e.what();
    }
  };

  double t0 = nowMs();
  std::vector<std::thread> pool;
  for (int t = 0; t < threads; ++t) pool.emplace_back(body, t);
  for (auto& th : pool) th.join();
  double ms = nowMs() - t0;

  bool ok = true;
  uint64_t ops = 0;
  for (int t = 0; t < threads; ++t) {
    ops += workers[t].ops;
    if (!workers[t].failure.empty()) {
      ok = false;
      std::cout << "FAIL thread " << t << ": " << workers[t].failure << "\n";
    }
  }
  // compare every subtree with its model
  std::string dump = fs.dumpTree();
  for (int t = 0; t < threads && ok; ++t) {
    std::string pre = "/t" + std::to_string(t) + "/";
    std::string actual;
    std::istringstream in(dump);
    std::string line;
    while (std::getline(in, line))
      if (line.compare(0, pre.size(), pre) == 0) actual += line + "\n";
    std::string expected = pre + " dir\n";
    Model::dump(workers[t].model.root, "/t" + std::to_string(t), expected);
    if (actual != expected) {
      ok = false;
      std::cout << "FAIL: subtree /t" << t << " differs from the model of thread " << t << "\n";
    }
  }
  std::set<std::string> expectShared;
  for (auto& w : workers)
    for (auto& kv : w.shared) expectShared.insert(kv.first);
  std::set<std::string> actualShared;
  for (auto& e : fs.list("/shared")) actualShared.insert(e.name);
  if (expectShared != actualShared) {
    ok = false;
    std::cout << "FAIL: /shared holds " << actualShared.size() << " entries, expected " << expectShared.size() << "\n";
  }
  fs.unmount();
  FsckReport r = fsck(*dev, false);
  if (!r.pristine()) {
    ok = false;
    std::cout << r.toString();
  }
  uint64_t okOps = 0, rej = 0, full = 0;
  for (auto& w : workers) {
    okOps += w.ok;
    rej += w.rejected;
    full += w.full;
  }
  std::cout << "\nSTRESS: " << threads << " threads, " << ops << " operations in " << num(ms, 1) << " ms (" << okOps << " succeeded, " << rej
            << " correctly rejected, " << full << " disk-full)\n"
            << (ok ? "STRESS RESULT: PASS - every subtree matches its model, fsck clean\n" : "STRESS RESULT: FAIL\n");
  Csv csv(o.outDir + "/stress_summary.csv", {"threads", "operations", "succeeded", "rejected", "disk_full", "milliseconds", "result"});
  csv.row({std::to_string(threads), std::to_string(ops), std::to_string(okOps), std::to_string(rej), std::to_string(full), num(ms, 1), ok ? "pass" : "fail"});
  return ok ? 0 : 1;
}

}  // namespace tools
