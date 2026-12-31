// Benchmarks: what does the journal cost, and what does it buy?
//   A. per-operation cost (device block writes, barriers, time) with and without the journal
//   B. recovery time (journal replay) versus fsck time as the file system grows
#include <algorithm>
#include <cstdio>
#include <filesystem>

#include "common.h"

namespace tools {
namespace {

struct Phase {
  std::string name;
  int ops;
  std::function<void(FileSystem&, int)> run;
};

double median(std::vector<double> v) {
  std::sort(v.begin(), v.end());
  return v.empty() ? 0 : v[v.size() / 2];
}

void populate(FileSystem& fs, uint32_t files) {
  uint32_t perDir = 600;
  for (uint32_t i = 0; i < files; ++i) {
    if (i % perDir == 0) fs.mkdir("/d" + std::to_string(i / perDir));
    std::string path = "/d" + std::to_string(i / perDir) + "/f" + std::to_string(i);
    fs.writeFile(path, generateData(2000 + (i * 977) % 30000, i));
  }
}

}  // namespace

int runBench(const Options& o) {
  std::filesystem::create_directories(o.outDir);
  // ----------------------------------------------------------- A: operation costs
  const int N = o.quick ? 100 : 400;
  std::vector<Phase> phases;
  phases.push_back({"mkdir", N / 2, [](FileSystem& f, int i) { f.mkdir("/b/dir" + std::to_string(i)); }});
  phases.push_back({"create empty file", N, [](FileSystem& f, int i) { f.createFile("/b/e" + std::to_string(i)); }});
  phases.push_back({"write 1 KB file", N, [](FileSystem& f, int i) { f.writeFile("/b/s" + std::to_string(i), generateData(1024, i)); }});
  phases.push_back({"write 64 KB file", N / 4, [](FileSystem& f, int i) { f.writeFile("/b/m" + std::to_string(i), generateData(65536, i)); }});
  phases.push_back({"append 4 KB to a log", N, [](FileSystem& f, int i) { f.appendFile("/b/log", generateData(4096, i)); }});
  phases.push_back({"overwrite 1 KB file", N, [](FileSystem& f, int i) { f.writeFile("/b/s" + std::to_string(i), generateData(1024, i + 99)); }});
  phases.push_back({"rename", N / 2, [](FileSystem& f, int i) { f.rename("/b/e" + std::to_string(i), "/b/r" + std::to_string(i)); }});
  phases.push_back({"remove file", N, [](FileSystem& f, int i) { f.removeFile("/b/s" + std::to_string(i)); }});
  phases.push_back({"read 1 KB file", N / 2, [](FileSystem& f, int i) { f.readFile("/b/r" + std::to_string(i)); }});

  Csv ops(o.outDir + "/bench_operations.csv",
          {"variant", "phase", "operations", "ms_total", "ms_per_op", "block_writes_per_op", "barriers_per_op", "journal_writes_per_op", "home_writes_per_op",
           "data_writes_per_op"});
  std::cout << "\nBENCHMARK A - cost of one operation (disk image in a real file)\n";
  std::cout << "  " << std::left << std::setw(24) << "operation" << std::right << std::setw(14) << "writes/op" << std::setw(16) << "writes/op (nj)"
            << std::setw(14) << "barriers/op" << std::setw(12) << "ms/op" << std::setw(14) << "ms/op (nj)" << "\n";
  std::map<std::string, std::vector<double>> table;  // phase -> {w_j, w_n, b_j, ms_j, ms_n}
  for (int j = 1; j >= 0; --j) {
    std::string path = o.outDir + "/bench_tmp.img";
    auto dev = BlockDevice::createImage(path, 8192);
    FileSystem::mkfs(*dev, 2048);
    FileSystem fs(*dev);
    MountOptions mo;
    mo.journal = j == 1;
    fs.mount(mo);
    fs.mkdir("/b");
    for (auto& ph : phases) {
      dev->resetStats();
      fs.resetStats();
      double t0 = nowMs();
      for (int i = 0; i < ph.ops; ++i) ph.run(fs, i);
      double ms = nowMs() - t0;
      const FsStats& st = fs.stats();
      double w = static_cast<double>(dev->writeCount()) / ph.ops, b = static_cast<double>(dev->flushCount()) / ph.ops;
      ops.row({j ? "journal" : "no-journal", std::string("\"") + ph.name + "\"", std::to_string(ph.ops), num(ms), num(ms / ph.ops, 4), num(w, 2), num(b, 2),
               num(static_cast<double>(st.journalWrites) / ph.ops, 2), num(static_cast<double>(st.homeWrites) / ph.ops, 2),
               num(static_cast<double>(st.dataWrites) / ph.ops, 2)});
      auto& row = table[ph.name];
      if (row.empty()) row.assign(5, 0);
      if (j) {
        row[0] = w;
        row[2] = b;
        row[3] = ms / ph.ops;
      } else {
        row[1] = w;
        row[4] = ms / ph.ops;
      }
    }
    fs.unmount();
    dev.reset();
    std::remove(path.c_str());
  }
  for (auto& ph : phases) {
    auto& r = table[ph.name];
    std::cout << "  " << std::left << std::setw(24) << ph.name << std::right << std::setw(14) << num(r[0], 1) << std::setw(16) << num(r[1], 1)
              << std::setw(14) << num(r[2], 1) << std::setw(12) << num(r[3], 3) << std::setw(14) << num(r[4], 3) << "\n";
  }

  // ------------------------------------------------- B: recovery time vs fsck time
  std::vector<uint32_t> sizes = o.quick ? std::vector<uint32_t>{2048, 4096, 8192} : std::vector<uint32_t>{2048, 4096, 8192, 16384, 32768, 65536};
  Csv rec(o.outDir + "/bench_recovery.csv",
          {"blocks", "size_mb", "files", "mount_clean_ms", "journal_recovery_ms", "journal_recovery_block_writes", "fsck_check_ms", "fsck_repair_ms"});
  std::cout << "\nBENCHMARK B - recovery after a crash: journal replay vs a full fsck scan\n";
  std::cout << "  " << std::left << std::setw(10) << "blocks" << std::setw(10) << "size MB" << std::setw(10) << "files" << std::setw(16) << "clean mount ms"
            << std::setw(18) << "journal replay ms" << std::setw(14) << "fsck ms" << std::setw(16) << "fsck -r ms" << "\n";
  for (uint32_t blocks : sizes) {
    uint32_t files = blocks / 12;
    auto dev = BlockDevice::memory(blocks);
    FileSystem::mkfs(*dev, std::max<uint32_t>(512, blocks / 4));
    {
      FileSystem fs(*dev);
      fs.mount();
      populate(fs, files);
      fs.unmount();
    }
    std::vector<uint8_t> clean = dev->durableImage();
    std::vector<double> mountClean, recovery, fsckMs, repairMs;
    uint64_t recWrites = 0;
    for (int rep = 0; rep < 3; ++rep) {
      // clean mount
      {
        auto d = BlockDevice::fromBytes(clean);
        FileSystem fs(*d);
        double t0 = nowMs();
        fs.mount();
        mountClean.push_back(nowMs() - t0);
        fs.unmount();
      }
      // fsck on the clean image
      {
        auto d = BlockDevice::fromBytes(clean);
        double t0 = nowMs();
        FsckReport r = fsck(*d, false);
        fsckMs.push_back(nowMs() - t0);
        if (!r.pristine()) std::cout << "  (warning: image not pristine)\n";
      }
      // crash after the commit record of a write, then recover with the journal
      {
        auto d = BlockDevice::fromBytes(clean);
        {
          FileSystem fs(*d);
          fs.mount();
          d->armAtPoint("journal_after_commit");
          try {
            fs.writeFile("/d0/crashed", generateData(30000, 5));
          } catch (const CrashException&) {
          }
        }
        d->powerOn();
        FileSystem fs(*d);
        d->resetStats();
        double t0 = nowMs();
        MountInfo mi = fs.mount();
        recovery.push_back(nowMs() - t0);
        recWrites = d->writeCount();
        if (!mi.replayed) std::cout << "  (warning: recovery did not replay)\n";
      }
      // crash without a journal, then repair with fsck -r
      {
        auto d = BlockDevice::fromBytes(clean);
        {
          FileSystem fs(*d);
          MountOptions mo;
          mo.journal = false;
          fs.mount(mo);
          d->armAtPoint("home_after_inodes");
          try {
            fs.writeFile("/d0/crashed", generateData(30000, 5));
          } catch (const CrashException&) {
          }
        }
        d->powerOn();
        double t0 = nowMs();
        FsckReport r = fsck(*d, true);
        repairMs.push_back(nowMs() - t0);
        if (!r.clean()) std::cout << "  (warning: repair left errors)\n";
      }
    }
    rec.row({std::to_string(blocks), num(blocks * 4.0 / 1024, 0), std::to_string(files), num(median(mountClean), 3), num(median(recovery), 3),
             std::to_string(recWrites), num(median(fsckMs), 3), num(median(repairMs), 3)});
    std::cout << "  " << std::left << std::setw(10) << blocks << std::setw(10) << num(blocks * 4.0 / 1024, 0) << std::setw(10) << files << std::setw(16)
              << num(median(mountClean), 2) << std::setw(18) << num(median(recovery), 2) << std::setw(14) << num(median(fsckMs), 1) << std::setw(16)
              << num(median(repairMs), 1) << "\n";
  }
  return 0;
}

}  // namespace tools
