// Model-based random testing with random power failures.
//
// Random operations run against the real file system and a simple in-memory model. After
// every operation both must agree on success or failure, and now and then on the complete
// tree. With the journal on, power failures of every kind are injected at random: after the
// reboot the tree must equal the model either before or after the interrupted operation, and
// fsck must find the image clean.
#include <algorithm>

#include "model.h"

namespace tools {
namespace {

struct FuzzStats {
  uint64_t ops = 0, ok = 0, semanticErrors = 0, resourceErrors = 0, crashes = 0, replays = 0, discards = 0, remounts = 0;
  uint64_t keptOld = 0, keptNew = 0;
  std::vector<std::string> failures;
};

std::string where(uint64_t seed, uint64_t step, const Planned& p) {
  return "seed " + std::to_string(seed) + " step " + std::to_string(step) + " [" + p.describe() + "]";
}

void fuzzOne(uint64_t seed, int iterations, bool journal, bool crashes, FuzzStats& st) {
  Rng rng(seed);
  auto dev = BlockDevice::memory(512);
  FileSystem::mkfs(*dev, 128);
  MountOptions mo;
  mo.journal = journal;
  auto fs = std::make_unique<FileSystem>(*dev);
  fs->mount(mo);
  Model model;
  static const char* kPoints[] = {"journal_after_desc", "journal_after_data", "journal_after_commit", "journal_after_jsb",
                                  "home_after_inodes", "home_after_bitmaps", "home_after_dirs"};

  auto fail = [&](const std::string& s) {
    if (st.failures.size() < 30) st.failures.push_back(s);
  };

  for (int step = 0; step < iterations && st.failures.empty(); ++step) {
    Planned p = planOp(model, rng, 40);
    Model next = model;
    bool expectOk = modelApply(next, p);
    bool armed = false, reorder = false;
    if (crashes && journal && rng.chance(14)) {
      int kind = static_cast<int>(rng.below(4));
      if (kind == 3) {
        dev->enableReorder(rng.next(), ReorderKeep::Random);
        reorder = true;
        kind = 0;
      }
      if (kind == 0) dev->armAfterWrites(rng.below(30));
      else if (kind == 1) dev->armTornWrite(1 + rng.below(30), static_cast<uint8_t>(1 + rng.below(254)));
      else dev->armAtPoint(kPoints[rng.below(7)]);
      armed = true;
    }
    ++st.ops;
    bool crashed = false, resource = false, semantic = false, success = false;
    try {
      fsApply(*fs, p, "");
      success = true;
    } catch (const CrashException&) {
      crashed = true;
    } catch (const FsError& e) {
      if (isResourceError(e.what())) resource = true;
      else semantic = true;
    }
    if (armed && !crashed) {
      dev->disarm();
      if (reorder) dev->disableReorder();
    }

    if (crashed) {
      ++st.crashes;
      if (reorder) dev->disableReorder();
      dev->powerOn();
      fs = std::make_unique<FileSystem>(*dev);
      MountInfo mi = fs->mount(mo);
      if (mi.replayed) ++st.replays;
      if (mi.discarded) ++st.discards;
      std::string d = fs->dumpTree();
      if (d == model.digest()) {
        ++st.keptOld;
      } else if (expectOk && d == next.digest()) {
        model = next;
        ++st.keptNew;
      } else {
        fail(where(seed, step, p) + ": after the crash the tree is neither the old nor the new state");
        break;
      }
      fs->unmount();
      FsckReport r = fsck(*dev, false);
      if (!r.pristine()) {
        fail(where(seed, step, p) + ": fsck after recovery: " + r.toString());
        break;
      }
      fs = std::make_unique<FileSystem>(*dev);
      fs->mount(mo);
      continue;
    }
    if (success) {
      if (!expectOk) {
        fail(where(seed, step, p) + ": succeeded but the model says it must fail");
        break;
      }
      model = next;
      ++st.ok;
    } else if (semantic) {
      if (expectOk) {
        fail(where(seed, step, p) + ": failed but the model says it must succeed");
        break;
      }
      ++st.semanticErrors;
    } else if (resource) {
      ++st.resourceErrors;
      // a failed operation must not have changed anything
      if (fs->dumpTree() != model.digest()) {
        fail(where(seed, step, p) + ": a failed operation changed the file system");
        break;
      }
    }
    // periodic full comparison, remount and fsck
    if (step % 25 == 24) {
      if (fs->dumpTree() != model.digest()) {
        fail(where(seed, step, p) + ": file system and model differ");
        break;
      }
    }
    if (step % 90 == 89) {
      fs->unmount();
      FsckReport r = fsck(*dev, false);
      if (!r.pristine()) {
        fail(where(seed, step, p) + ": fsck after clean unmount: " + r.toString());
        break;
      }
      fs = std::make_unique<FileSystem>(*dev);
      MountInfo mi = fs->mount(mo);
      ++st.remounts;
      if (mi.wasDirty) {
        fail(where(seed, step, p) + ": remount after clean unmount found the dirty flag");
        break;
      }
    }
  }
  if (st.failures.empty()) {
    // final: contents of every file
    std::vector<std::pair<std::string, bool>> all;
    model.paths(model.root, "", all);
    for (auto& pr : all) {
      if (pr.second) continue;
      std::vector<std::string> c = Model::split(pr.first);
      Node* n = model.find(c, c.size());
      if (!n || fs->readFile(pr.first) != n->data) {
        fail("seed " + std::to_string(seed) + ": content mismatch in " + pr.first);
        break;
      }
    }
    if (fs->dumpTree() != model.digest()) fail("seed " + std::to_string(seed) + ": final tree differs from the model");
  }
  if (fs && fs->mounted()) fs->unmount();
  FsckReport r = fsck(*dev, false);
  if (!r.pristine() && st.failures.empty()) fail("seed " + std::to_string(seed) + ": final fsck: " + r.toString());
}

}  // namespace

int runFuzz(const Options& o) {
  int seeds = o.seeds > 0 ? o.seeds : (o.quick ? 6 : 40);
  int iters = o.iterations > 0 ? o.iterations : (o.quick ? 250 : 700);
  Csv csv(o.outDir + "/fuzz_summary.csv",
          {"variant", "seeds", "operations", "succeeded", "rejected_correctly", "disk_full_errors", "power_failures", "replayed", "discarded",
           "recovered_to_old", "recovered_to_new", "failures"});
  bool allOk = true;
  struct V {
    const char* name;
    bool journal, crashes;
  };
  for (V v : {V{"journal, random power failures", true, true}, V{"journal, no crashes", true, false}, V{"no journal, no crashes", false, false}}) {
    FuzzStats st;
    for (int s = 1; s <= seeds; ++s) {
      fuzzOne(static_cast<uint64_t>(s) * 7919 + 13, iters, v.journal, v.crashes, st);
      if (!st.failures.empty()) break;
    }
    std::cout << "\nFUZZ (" << v.name << "): " << seeds << " seeds x " << iters << " operations\n"
              << "  " << st.ops << " operations: " << st.ok << " succeeded, " << st.semanticErrors << " correctly rejected, " << st.resourceErrors
              << " disk-full errors (state unchanged)\n";
    if (v.crashes)
      std::cout << "  " << st.crashes << " power failures: " << st.replays << " recoveries replayed a transaction, " << st.discards
                << " discarded one; " << st.keptOld << " ended in the old state, " << st.keptNew << " in the new state\n";
    csv.row({std::string("\"") + v.name + "\"", std::to_string(seeds), std::to_string(st.ops), std::to_string(st.ok),
             std::to_string(st.semanticErrors), std::to_string(st.resourceErrors), std::to_string(st.crashes), std::to_string(st.replays),
             std::to_string(st.discards), std::to_string(st.keptOld), std::to_string(st.keptNew), std::to_string(st.failures.size())});
    if (!st.failures.empty()) {
      allOk = false;
      for (auto& f : st.failures) std::cout << "  FAIL: " << f << "\n";
    }
  }
  std::cout << (allOk ? "FUZZ RESULT: PASS\n" : "FUZZ RESULT: FAIL\n");
  return allOk ? 0 : 1;
}

}  // namespace tools
