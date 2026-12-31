// The workloads that are crash-tested: every operation is interrupted at every possible point.
#include "common.h"

namespace tools {

static Op op(const std::string& name, std::function<void(FileSystem&)> f, bool fail = false) {
  Op o;
  o.name = name;
  o.run = std::move(f);
  o.expectFail = fail;
  return o;
}

static std::string D(size_t n, uint64_t seed) { return generateData(n, seed); }

Workload mainWorkload() {
  Workload w;
  w.name = "main";
  w.blocks = 1024;
  w.ninodes = 256;
  auto& t = w.tested;
  t.push_back(op("mkdir /docs", [](FileSystem& f) { f.mkdir("/docs"); }));
  t.push_back(op("mkdir /docs/sub", [](FileSystem& f) { f.mkdir("/docs/sub"); }));
  t.push_back(op("create /docs/empty.txt", [](FileSystem& f) { f.createFile("/docs/empty.txt"); }));
  t.push_back(op("write /docs/a.txt (23 B)", [](FileSystem& f) { f.writeFile("/docs/a.txt", "hello journaling world\n"); }));
  t.push_back(op("write /docs/b.bin (20000 B)", [](FileSystem& f) { f.writeFile("/docs/b.bin", D(20000, 1)); }));
  t.push_back(op("append /docs/a.txt (100 B, same block)", [](FileSystem& f) { f.appendFile("/docs/a.txt", D(100, 2)); }));
  t.push_back(op("append /docs/b.bin (3000 B, crosses block)", [](FileSystem& f) { f.appendFile("/docs/b.bin", D(3000, 3)); }));
  t.push_back(op("write /big.bin (100000 B, indirect block)", [](FileSystem& f) { f.writeFile("/big.bin", D(100000, 4)); }));
  t.push_back(op("append /big.bin (5000 B, indirect grows)", [](FileSystem& f) { f.appendFile("/big.bin", D(5000, 5)); }));
  t.push_back(op("overwrite /docs/a.txt (9000 B, grows)", [](FileSystem& f) { f.writeFile("/docs/a.txt", D(9000, 6)); }));
  t.push_back(op("overwrite /docs/b.bin (10 B, shrinks)", [](FileSystem& f) { f.writeFile("/docs/b.bin", D(10, 7)); }));
  t.push_back(op("rename /docs/a.txt -> /docs/sub/a2.txt", [](FileSystem& f) { f.rename("/docs/a.txt", "/docs/sub/a2.txt"); }));
  t.push_back(op("rename dir /docs/sub -> /sub2", [](FileSystem& f) { f.rename("/docs/sub", "/sub2"); }));
  t.push_back(op("mkdir /sub2/deep", [](FileSystem& f) { f.mkdir("/sub2/deep"); }));
  t.push_back(op("write /sub2/deep/x (5000 B)", [](FileSystem& f) { f.writeFile("/sub2/deep/x", D(5000, 8)); }));
  t.push_back(op("rename /sub2/deep/x -> /sub2/deep/y", [](FileSystem& f) { f.rename("/sub2/deep/x", "/sub2/deep/y"); }));
  t.push_back(op("remove /big.bin (frees indirect block)", [](FileSystem& f) { f.removeFile("/big.bin"); }));
  t.push_back(op("remove /docs/empty.txt", [](FileSystem& f) { f.removeFile("/docs/empty.txt"); }));
  t.push_back(op("remove /sub2/deep/y", [](FileSystem& f) { f.removeFile("/sub2/deep/y"); }));
  t.push_back(op("rmdir /sub2/deep", [](FileSystem& f) { f.rmdir("/sub2/deep"); }));
  t.push_back(op("write /docs/c.bin (13 blocks, indirect starts)", [](FileSystem& f) { f.writeFile("/docs/c.bin", D(12 * 4096 + 1, 9)); }));
  t.push_back(op("append /docs/c.bin (1 B)", [](FileSystem& f) { f.appendFile("/docs/c.bin", "z"); }));
  t.push_back(op("append to missing /docs/new.log (creates)", [](FileSystem& f) { f.appendFile("/docs/new.log", D(300, 10)); }));
  t.push_back(op("remove /docs/b.bin", [](FileSystem& f) { f.removeFile("/docs/b.bin"); }));
  t.push_back(op("remove /sub2/a2.txt (the renamed file)", [](FileSystem& f) { f.removeFile("/sub2/a2.txt"); }));
  t.push_back(op("rmdir /sub2", [](FileSystem& f) { f.rmdir("/sub2"); }));
  t.push_back(op("overwrite /docs/c.bin with empty", [](FileSystem& f) { f.writeFile("/docs/c.bin", ""); }));
  return w;
}

Workload dirGrowthWorkload() {
  Workload w;
  w.name = "dirgrow";
  w.blocks = 1024;
  w.ninodes = 400;
  w.setup.push_back(op("fill directory", [](FileSystem& f) {
    f.mkdir("/d");
    for (int i = 0; i < 127; ++i) f.createFile("/d/f" + std::to_string(i));
  }));
  auto& t = w.tested;
  t.push_back(op("create /d/f127 (fills the directory block)", [](FileSystem& f) { f.createFile("/d/f127"); }));
  t.push_back(op("create /d/f128 (directory grows by a block)", [](FileSystem& f) { f.createFile("/d/f128"); }));
  t.push_back(op("remove /d/f5", [](FileSystem& f) { f.removeFile("/d/f5"); }));
  t.push_back(op("write /d/g (reuses the freed slot)", [](FileSystem& f) { f.writeFile("/d/g", D(5000, 11)); }));
  t.push_back(op("rename /d/f128 -> /d/h", [](FileSystem& f) { f.rename("/d/f128", "/d/h"); }));
  t.push_back(op("mkdir /d2", [](FileSystem& f) { f.mkdir("/d2"); }));
  t.push_back(op("rename /d/g -> /d2/g", [](FileSystem& f) { f.rename("/d/g", "/d2/g"); }));
  t.push_back(op("remove /d/f0", [](FileSystem& f) { f.removeFile("/d/f0"); }));
  return w;
}

Workload nearFullWorkload() {
  Workload w;
  w.name = "nearfull";
  w.blocks = 200;
  w.ninodes = 64;
  w.setup.push_back(op("fill the disk", [](FileSystem& f) {
    int i = 0;
    while (f.usage().freeBlocks > 30) {
      f.writeFile("/fill" + std::to_string(i), D(4096 * 6, i));
      ++i;
    }
  }));
  auto& t = w.tested;
  t.push_back(op("write /fits (8 blocks)", [](FileSystem& f) { f.writeFile("/fits", D(4096 * 8, 21)); }));
  t.push_back(op("write /toobig (needs more than is free): must fail cleanly", [](FileSystem& f) { f.writeFile("/toobig", D(4096 * 60, 22)); }, true));
  t.push_back(op("append /fits (too much): must fail cleanly", [](FileSystem& f) { f.appendFile("/fits", D(4096 * 60, 23)); }, true));
  t.push_back(op("remove /fill0", [](FileSystem& f) { f.removeFile("/fill0"); }));
  t.push_back(op("write /toobig (now fits)", [](FileSystem& f) { f.writeFile("/toobig", D(4096 * 5, 24)); }));
  t.push_back(op("overwrite /fits (copy-on-write needs free space)", [](FileSystem& f) { f.writeFile("/fits", D(4096 * 2, 25)); }));
  return w;
}

}  // namespace tools
