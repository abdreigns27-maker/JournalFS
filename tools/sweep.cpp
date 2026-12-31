// Exhaustive crash sweeps.
//
// For every operation of a workload, a power failure is injected before every single block
// write the operation performs (and also torn writes, named crash points and random subsets
// of un-flushed writes). The machine then "reboots": the file system is mounted again (which
// runs recovery), unmounted, and checked with fsck.
//
// What must hold with the journal on, for every single scenario:
//   1. fsck finds the image perfectly consistent;
//   2. the visible state is exactly the state BEFORE the interrupted operation or exactly the
//      state AFTER it (atomicity) - nothing in between;
//   3. along the in-order sweep the outcome changes from "before" to "after" exactly once.
// With the journal off the same sweeps are expected to find damage; they show what the
// journal prevents. fsck -r must be able to repair the damage in every case.
#include <algorithm>
#include <cstring>
#include <set>

#include "common.h"

namespace tools {
namespace {

enum Model { M_AFTER_N = 0, M_TORN = 1, M_POINT = 2, M_REORDER = 3, M_COUNT = 4 };
const char* const kModelNames[M_COUNT] = {"crash-before-write-k", "torn-write-k", "named-crash-point", "reorder-subsets"};
const char* const kPoints[] = {"journal_after_desc", "journal_after_data", "journal_after_commit", "journal_after_jsb",
                               "home_after_inodes", "home_after_bitmaps", "home_after_dirs"};

struct Variant {
  std::string name;
  bool journal;
  bool barriers;
  bool onlyReorder;  // negative control: only the reorder model makes sense
};

struct Totals {
  uint64_t scenarios = 0, pristine = 0, stateOk = 0, unreadable = 0, inconsistent = 0, other = 0;
  uint64_t repairTried = 0, repairClean = 0;
  uint64_t bothOk = 0;  // pristine AND before/after
};

struct Scenario {
  bool crashed = false;
  bool mountFailed = false;
  bool pristine = false;
  int state = 0;  // 0 before, 1 after, 2 other, 3 unreadable
  bool repairTried = false, repairClean = false;
  std::string note;
};

struct OpContext {
  std::string workload;
  std::string opName;
  const Op* op = nullptr;
  Variant var;
  MountOptions mo;
  std::vector<uint8_t> pre, post;
  std::string digestBefore, digestAfter;
  uint64_t writes = 0;
  std::vector<std::string> kinds;
  bool harnessError = false;
};

std::vector<std::string> classify(const std::vector<uint32_t>& blks, const Superblock& sb, bool journal) {
  std::vector<std::string> out(blks.size());
  const uint32_t log0 = sb.journal_start + 1;
  size_t firstLog = blks.size(), lastLog = 0;
  for (size_t i = 0; i < blks.size(); ++i)
    if (blks[i] >= log0 && blks[i] < sb.journal_start + sb.journal_blocks) {
      if (firstLog == blks.size()) firstLog = i;
      lastLog = i;
    }
  for (size_t i = 0; i < blks.size(); ++i) {
    uint32_t b = blks[i];
    std::string k;
    if (b == 0) k = "superblock";
    else if (b == sb.journal_start) k = "journal superblock (transaction finished)";
    else if (b >= log0 && b < sb.journal_start + sb.journal_blocks) {
      if (i == firstLog) k = "journal descriptor";
      else if (i == lastLog) k = "journal commit record";
      else k = "journal block image";
    } else if (b < sb.itable_start) k = journal ? "home: bitmap" : "bitmap";
    else if (b < sb.data_start) k = journal ? "home: inode table" : "inode table";
    else if (journal && i < firstLog) k = "file data";
    else k = journal ? "home: directory/indirect block" : "directory/indirect/data block";
    out[i] = k;
  }
  return out;
}

Scenario runOne(const OpContext& c, int model, uint64_t k, uint64_t seed, const char* point, uint8_t tearMask = 0x0F) {
  Scenario s;
  auto dev = BlockDevice::fromBytes(c.pre);
  FileSystem fs(*dev);
  fs.mount(c.mo);
  if (model == M_REORDER) dev->enableReorder(seed, ReorderKeep::Random);
  switch (model) {
    case M_AFTER_N:
    case M_REORDER: dev->armAfterWrites(k); break;
    case M_TORN: dev->armTornWrite(k + 1, tearMask); break;
    case M_POINT: dev->armAtPoint(point); break;
  }
  try {
    c.op->run(fs);
  } catch (const CrashException&) {
    s.crashed = true;
  } catch (const FsError& e) {
    if (!c.op->expectFail) s.note = std::string("unexpected error: ") + e.what();
    return s;
  }
  if (!s.crashed) return s;
  dev->disableReorder();
  dev->powerOn();

  FileSystem fs2(*dev);
  try {
    fs2.mount(c.mo);
  } catch (const FsError& e) {
    s.mountFailed = true;
    s.note = std::string("mount failed: ") + e.what();
    s.state = 3;
  }
  if (!s.mountFailed) {
    try {
      std::string d = fs2.dumpTree();
      s.state = d == c.digestBefore ? 0 : d == c.digestAfter ? 1 : 2;
    } catch (const FsError& e) {
      s.state = 3;
      s.note = std::string("tree unreadable: ") + e.what();
    }
    try {
      fs2.unmount();
    } catch (const std::exception&) {
    }
  }
  FsckReport r = fsck(*dev, false);
  s.pristine = r.pristine();
  if (!s.pristine) {
    s.repairTried = true;
    fsck(*dev, true);
    s.repairClean = fsck(*dev, false).pristine();
    if (s.note.empty()) s.note = r.toString().substr(0, 160);
  }
  return s;
}

void tally(Totals& t, const Scenario& s) {
  ++t.scenarios;
  if (s.pristine) ++t.pristine;
  if (s.state <= 1) ++t.stateOk;
  if (s.state == 2) ++t.other;
  if (s.state == 3) ++t.unreadable;
  if (!s.pristine) ++t.inconsistent;
  if (s.pristine && s.state <= 1) ++t.bothOk;
  if (s.repairTried) {
    ++t.repairTried;
    if (s.repairClean) ++t.repairClean;
  }
}

struct Failure {
  std::string text;
};

}  // namespace

// ------------------------------------------------------------------- driver
int runSweeps(const Options& o) {
  std::vector<Workload> workloads;
  if (o.workload == "all" || o.workload == "main") workloads.push_back(mainWorkload());
  if (o.workload == "all" || o.workload == "dirgrow") workloads.push_back(dirGrowthWorkload());
  if (o.workload == "all" || o.workload == "nearfull") workloads.push_back(nearFullWorkload());
  if (workloads.empty()) {
    std::cerr << "unknown workload '" << o.workload << "'\n";
    return 2;
  }
  const int reorderSeeds = o.seeds > 0 ? o.seeds : (o.quick ? 2 : 4);
  std::vector<Variant> variants = {{"journal", true, true, false},
                                   {"no-journal", false, true, false},
                                   {"journal, barriers OFF (negative control)", true, false, true}};

  Csv summary(o.outDir + "/sweep_summary.csv",
              {"workload", "variant", "model", "scenarios", "consistent", "state_before_or_after", "consistent_and_atomic",
               "inconsistent", "unreadable", "partial_state", "fsck_repair_attempts", "fsck_repair_clean"});
  Csv detail(o.outDir + "/sweep_detail.csv", {"workload", "variant", "op", "k", "write_kind", "outcome", "consistent"});

  std::map<std::string, Totals> grand;  // variant|model
  std::vector<std::string> failures;
  uint64_t monotonicViolations = 0, atomicFailureViolations = 0, harnessErrors = 0;
  std::map<std::string, uint64_t> commitPoint;  // op -> number of writes before the state flips to "after"
  Csv commits(o.outDir + "/commit_points.csv", {"workload", "op", "writes_in_journal_mode", "first_write_index_with_new_state"});

  for (const Workload& w : workloads) {
    for (const Variant& var : variants) {
      MountOptions mo;
      mo.journal = var.journal;
      mo.barriers = var.barriers;
      // initial image (setup operations are not crash-tested)
      auto base = BlockDevice::memory(w.blocks);
      FileSystem::mkfs(*base, w.ninodes);
      {
        FileSystem fs(*base);
        MountOptions setupOpts;
        setupOpts.journal = var.journal;
        fs.mount(setupOpts);
        for (const Op& s : w.setup) s.run(fs);
        fs.unmount();
      }
      std::vector<uint8_t> pre = base->durableImage();
      Superblock sb;
      {
        Block b = newBlock();
        base->read(0, b.data());
        sb.decode(b);
      }

      std::map<int, Totals> perModel;
      for (const Op& op : w.tested) {
        OpContext c;
        c.workload = w.name;
        c.opName = op.name;
        c.op = &op;
        c.var = var;
        c.mo = mo;
        c.pre = pre;
        // ---- baseline run without a crash
        {
          auto d = BlockDevice::fromBytes(pre);
          FileSystem f(*d);
          f.mount(mo);
          c.digestBefore = f.dumpTree();
          d->resetStats();
          std::vector<uint32_t> blks;
          d->setTracer([&](bool wr, uint32_t b) {
            if (wr) blks.push_back(b);
          });
          bool threw = false;
          std::string what;
          try {
            op.run(f);
          } catch (const FsError& e) {
            threw = true;
            what = e.what();
          }
          d->setTracer(nullptr);
          c.writes = d->writeCount();
          c.digestAfter = f.dumpTree();
          f.unmount();
          c.post = d->durableImage();
          c.kinds = classify(blks, sb, var.journal);
          if (op.expectFail) {
            if (!threw || c.writes != 0 || c.digestAfter != c.digestBefore) {
              ++atomicFailureViolations;
              failures.push_back(w.name + " / " + var.name + " / " + op.name + ": failing operation was not clean (threw=" +
                                 std::to_string(threw) + ", writes=" + std::to_string(c.writes) + ")");
            }
          } else if (threw) {
            ++harnessErrors;
            failures.push_back(w.name + " / " + op.name + ": operation failed unexpectedly: " + what);
          }
        }
        if (c.writes > 0) {
          std::vector<int> states;  // in-order sweep outcome per k
          for (int model = 0; model < M_COUNT; ++model) {
            if (var.onlyReorder && model != M_REORDER) continue;
            auto record = [&](const Scenario& s, uint64_t k, uint64_t seed, const std::string& label) {
              if (!s.crashed) return;
              tally(perModel[model], s);
              tally(grand[var.name + "|" + std::to_string(model)], s);
              bool bad = !(s.pristine && s.state <= 1);
              if (model == M_AFTER_N) {
                std::string outcome = s.state == 0 ? "old state" : s.state == 1 ? "new state" : s.state == 2 ? "partial state" : "unreadable";
                detail.row({w.name, "\"" + var.name + "\"", "\"" + op.name + "\"", std::to_string(k), "\"" + (k < c.kinds.size() ? c.kinds[k] : std::string("?")) + "\"",
                            outcome, s.pristine ? "yes" : "no"});
              }
              if (bad && var.journal && var.barriers) {
                failures.push_back(w.name + " / " + op.name + " / " + label + " seed " + std::to_string(seed) + ": " + (s.pristine ? "" : "INCONSISTENT ") +
                                   (s.state > 1 ? "NOT ATOMIC " : "") + s.note);
              }
            };
            if (model == M_AFTER_N) {
              for (uint64_t k = 0; k < c.writes; ++k) {
                Scenario s = runOne(c, model, k, 0, nullptr);
                record(s, k, 0, "before write " + std::to_string(k));
                if (s.crashed) states.push_back(s.state);
              }
              // the outcome must flip from old to new exactly once
              int flips = 0;
              for (size_t i = 1; i < states.size(); ++i)
                if (states[i] != states[i - 1]) ++flips;
              bool monotone = true;
              for (size_t i = 1; i < states.size(); ++i)
                if (states[i - 1] == 1 && states[i] == 0) monotone = false;
              if (var.journal && var.barriers && (!monotone || flips > 1)) {
                ++monotonicViolations;
                failures.push_back(w.name + " / " + op.name + ": outcome is not monotone along the write sequence");
              }
              if (var.journal && var.barriers) {
                uint64_t first = states.size();
                for (size_t i = 0; i < states.size(); ++i)
                  if (states[i] == 1) {
                    first = i;
                    break;
                  }
                commits.row({w.name, "\"" + op.name + "\"", std::to_string(c.writes), std::to_string(first)});
              }
            } else if (model == M_TORN) {
              // which 512-byte sectors of the torn block reach the disk: first half, second half, alternating, all but one, one only
              static const uint8_t kMasksFull[] = {0x0F, 0xF0, 0x55, 0xAA, 0x7F, 0xFE, 0x01};
              static const uint8_t kMasksQuick[] = {0x0F, 0xF0, 0x55};
              const uint8_t* masks = o.quick ? kMasksQuick : kMasksFull;
              size_t nMasks = o.quick ? sizeof(kMasksQuick) : sizeof(kMasksFull);
              for (size_t mi = 0; mi < nMasks; ++mi)
                for (uint64_t k = 0; k < c.writes; ++k)
                  record(runOne(c, model, k, 0, nullptr, masks[mi]), k, 0, "torn write " + std::to_string(k + 1));
            } else if (model == M_POINT) {
              for (const char* p : kPoints) record(runOne(c, model, 0, 0, p), 0, 0, std::string("point ") + p);
            } else {
              for (uint64_t k = 0; k < c.writes; ++k)
                for (int sd = 0; sd < reorderSeeds; ++sd) {
                  uint64_t seed = 1000 * (k + 1) + sd + 17 * c.opName.size();
                  record(runOne(c, model, k, seed, nullptr), k, seed, "reorder after write " + std::to_string(k));
                }
            }
          }
        }
        pre = c.post;
      }
      for (int model = 0; model < M_COUNT; ++model) {
        if (!perModel.count(model)) continue;
        const Totals& t = perModel[model];
        summary.row({w.name, "\"" + var.name + "\"", kModelNames[model], std::to_string(t.scenarios), std::to_string(t.pristine),
                     std::to_string(t.stateOk), std::to_string(t.bothOk), std::to_string(t.inconsistent), std::to_string(t.unreadable),
                     std::to_string(t.other), std::to_string(t.repairTried), std::to_string(t.repairClean)});
      }
    }
  }

  // ---- report
  std::cout << "\nCRASH SWEEP RESULTS\n";
  std::cout << "-------------------\n";
  bool ok = true;
  for (const Variant& var : {variants[0], variants[1], variants[2]}) {
    std::cout << "\n" << var.name << ":\n";
    for (int model = 0; model < M_COUNT; ++model) {
      auto it = grand.find(var.name + "|" + std::to_string(model));
      if (it == grand.end()) continue;
      const Totals& t = it->second;
      std::cout << "  " << kModelNames[model] << std::string(22 - std::strlen(kModelNames[model]), ' ') << t.scenarios << " crashes: " << t.bothOk
                << " consistent and atomic, " << t.inconsistent << " inconsistent, " << t.other << " partial, " << t.unreadable << " unreadable";
      if (t.repairTried) std::cout << "; fsck -r repaired " << t.repairClean << "/" << t.repairTried;
      std::cout << "\n";
      if (var.journal && var.barriers) {
        if (t.bothOk != t.scenarios) ok = false;
      }
      if (var.journal && var.barriers == false && model == M_REORDER && t.inconsistent == 0) {
        std::cout << "  !! negative control found no damage: the reorder model or the barriers are not doing their job\n";
        ok = false;
      }
      if (!var.journal && model == M_AFTER_N && t.inconsistent == 0) {
        std::cout << "  !! no-journal baseline found no damage: the sweep is not detecting problems\n";
        ok = false;
      }
      if (t.repairTried && t.repairClean != t.repairTried) {
        std::cout << "  !! fsck -r could not repair every damaged image\n";
        ok = false;
      }
    }
  }
  std::cout << "\nmonotonicity violations: " << monotonicViolations << ", atomic-failure violations: " << atomicFailureViolations
            << ", harness errors: " << harnessErrors << "\n";
  if (monotonicViolations || atomicFailureViolations || harnessErrors) ok = false;
  size_t shown = 0;
  for (const auto& f : failures) {
    if (shown++ >= 20) break;
    std::cout << "FAIL: " << f << "\n";
  }
  if (!failures.empty()) ok = false;
  std::cout << (ok ? "SWEEP RESULT: PASS - with the journal every crash recovered to the old or the new state, and fsck agreed\n"
                   : "SWEEP RESULT: FAIL\n");
  return ok ? 0 : 1;
}

// ------------------------------------------------------------ crash during recovery
int runRecoverySweeps(const Options& o) {
  std::vector<Workload> workloads;
  workloads.push_back(mainWorkload());
  workloads.push_back(dirGrowthWorkload());
  uint64_t scenarios = 0, good = 0, replays = 0, deep = 0;
  std::vector<std::string> failures;
  Csv csv(o.outDir + "/recovery_sweep.csv", {"workload", "scenarios", "ok", "double_fault_scenarios"});
  MountOptions mo;

  for (const Workload& w : workloads) {
    uint64_t wScen = 0, wGood = 0, wDeep = 0;
    auto base = BlockDevice::memory(w.blocks);
    FileSystem::mkfs(*base, w.ninodes);
    {
      FileSystem fs(*base);
      fs.mount(mo);
      for (const Op& s : w.setup) s.run(fs);
      fs.unmount();
    }
    std::vector<uint8_t> pre = base->durableImage();
    for (const Op& op : w.tested) {
      // baseline
      std::string before, after;
      uint64_t W;
      std::vector<uint8_t> post;
      {
        auto d = BlockDevice::fromBytes(pre);
        FileSystem f(*d);
        f.mount(mo);
        before = f.dumpTree();
        d->resetStats();
        try {
          op.run(f);
        } catch (const FsError&) {
        }
        W = d->writeCount();
        after = f.dumpTree();
        f.unmount();
        post = d->durableImage();
      }
      for (uint64_t k = 0; k < W; ++k) {
        // first crash: the operation is interrupted before write k
        auto d = BlockDevice::fromBytes(pre);
        {
          FileSystem f(*d);
          f.mount(mo);
          d->armAfterWrites(k);
          try {
            op.run(f);
          } catch (const CrashException&) {
          }
        }
        std::vector<uint8_t> crashImg = d->durableImage();
        // how many writes does a normal recovery of this image do?
        uint64_t R;
        bool replay;
        {
          auto t = BlockDevice::fromBytes(crashImg);
          FileSystem f(*t);
          MountInfo mi = f.mount(mo);
          R = t->writeCount();
          replay = mi.replayed;
        }
        if (replay) ++replays;
        // crash again inside the recovery: before each write, torn at each write, at each point
        auto attempt = [&](int how, uint64_t q, const char* point) {
          auto t = BlockDevice::fromBytes(crashImg);
          FileSystem f(*t);
          bool crashed = false;
          if (how == 0) t->armAfterWrites(q);
          else if (how == 1) t->armTornWrite(q + 1, static_cast<uint8_t>(q % 3 == 0 ? 0x0F : q % 3 == 1 ? 0xF0 : 0x55));
          else t->armAtPoint(point);
          try {
            f.mount(mo);
          } catch (const CrashException&) {
            crashed = true;
          }
          if (!crashed) return;
          t->powerOn();
          // third level: a second failure during the second recovery, at a pseudo-random write
          Rng rng(k * 1315423911ULL + q * 2654435761ULL + how + op.name.size());
          if (rng.chance(60)) {
            FileSystem f2(*t);
            t->armAfterWrites(rng.below(R + 1));
            try {
              f2.mount(mo);
            } catch (const CrashException&) {
              t->powerOn();
              ++wDeep;
            }
            t->disarm();  // the failure may not have happened if the recovery needed fewer writes
          }
          FileSystem f3(*t);
          f3.mount(mo);
          std::string d3 = f3.dumpTree();
          f3.unmount();
          FsckReport r = fsck(*t, false);
          ++wScen;
          bool okState = d3 == before || d3 == after;
          if (okState && r.pristine()) ++wGood;
          else failures.push_back(w.name + " / " + op.name + " / crash before write " + std::to_string(k) + " + second crash (" +
                                  std::to_string(how) + "," + std::to_string(q) + (point ? std::string(",") + point : "") + "): " +
                                  (r.pristine() ? "" : "INCONSISTENT ") + (okState ? "" : "NOT ATOMIC"));
        };
        for (uint64_t q = 0; q < R; ++q) {
          attempt(0, q, nullptr);
          attempt(1, q, nullptr);
        }
        for (const char* p : {"home_after_inodes", "home_after_bitmaps", "home_after_dirs"}) attempt(2, 0, p);
      }
      pre = post;
    }
    csv.row({w.name, std::to_string(wScen), std::to_string(wGood), std::to_string(wDeep)});
    scenarios += wScen;
    good += wGood;
    deep += wDeep;
  }
  std::cout << "\nCRASH-DURING-RECOVERY SWEEP\n"
            << "  " << scenarios << " scenarios (" << deep << " with a third failure inside the second recovery), " << replays
            << " first crashes needed a journal replay\n"
            << "  " << good << " recovered to the old or the new state with a perfectly consistent file system\n";
  size_t shown = 0;
  for (auto& f : failures)
    if (shown++ < 20) std::cout << "FAIL: " << f << "\n";
  bool ok = failures.empty() && good == scenarios && scenarios > 0;
  std::cout << (ok ? "RECOVERY SWEEP RESULT: PASS\n" : "RECOVERY SWEEP RESULT: FAIL\n");
  return ok ? 0 : 1;
}

}  // namespace tools
