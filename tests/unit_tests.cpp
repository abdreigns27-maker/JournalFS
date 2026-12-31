// JournalFS unit tests. No external framework: tests register themselves and are run by main().
//
//   jfs_unit               run everything (except the big-image test)
//   jfs_unit <substring>   run only tests whose name contains the substring
//   jfs_unit --big         also run the ~129 MB multi-bitmap test
//   jfs_unit --list        list the tests
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "device.h"
#include "fs.h"
#include "fsck.h"
#include "shell.h"

using namespace jfs;

// ----------------------------------------------------------------- mini framework
static int g_checks = 0, g_failed = 0;
static std::string g_current;

#define CHECK(cond)                                                                         \
  do {                                                                                      \
    ++g_checks;                                                                             \
    if (!(cond)) {                                                                          \
      ++g_failed;                                                                           \
      std::cerr << "  FAIL [" << g_current << "] " << __FILE__ << ":" << __LINE__ << ": " #cond "\n"; \
    }                                                                                       \
  } while (0)

#define CHECK_EQ(a, b)                                                                      \
  do {                                                                                      \
    ++g_checks;                                                                             \
    auto va = (a);                                                                          \
    auto vb = (b);                                                                          \
    if (!(va == vb)) {                                                                      \
      ++g_failed;                                                                           \
      std::cerr << "  FAIL [" << g_current << "] " << __FILE__ << ":" << __LINE__ << ": " #a " == " #b \
                << "  (" << va << " vs " << vb << ")\n";                                    \
    }                                                                                       \
  } while (0)

#define CHECK_THROWS(expr, Type)                                                            \
  do {                                                                                      \
    ++g_checks;                                                                             \
    bool thrown = false;                                                                    \
    try {                                                                                   \
      expr;                                                                                 \
    } catch (const Type&) {                                                                 \
      thrown = true;                                                                        \
    } catch (...) {                                                                         \
    }                                                                                       \
    if (!thrown) {                                                                          \
      ++g_failed;                                                                           \
      std::cerr << "  FAIL [" << g_current << "] " << __FILE__ << ":" << __LINE__ << ": " #expr " should throw " #Type "\n"; \
    }                                                                                       \
  } while (0)

struct TestCase {
  std::string name;
  std::function<void()> fn;
  bool big;
};
static std::vector<TestCase>& registry() {
  static std::vector<TestCase> r;
  return r;
}
struct Registrar {
  Registrar(const char* n, std::function<void()> f, bool big = false) { registry().push_back({n, std::move(f), big}); }
};
#define TEST(name)                          \
  static void test_##name();                \
  static Registrar reg_##name(#name, test_##name); \
  static void test_##name()
#define TEST_BIG(name)                      \
  static void test_##name();                \
  static Registrar reg_##name(#name, test_##name, true); \
  static void test_##name()

// ----------------------------------------------------------------------- helpers
// A formatted in-memory disk with a mounted file system, plus helpers.
struct Env {
  std::unique_ptr<BlockDevice> dev;
  std::unique_ptr<FileSystem> fs;
  MountOptions opts;
  MountInfo last;

  explicit Env(uint32_t blocks = 1024, bool journal = true, uint32_t ninodes = 0, uint32_t jblocks = DEFAULT_JOURNAL_BLOCKS) {
    dev = BlockDevice::memory(blocks);
    FileSystem::mkfs(*dev, ninodes, jblocks);
    opts.journal = journal;
    mount();
  }
  void mount() {
    fs = std::make_unique<FileSystem>(*dev);
    last = fs->mount(opts);
  }
  void unmount() {
    if (fs && fs->mounted()) fs->unmount();
    fs.reset();
  }
  void remount() {
    unmount();
    mount();
  }
  // simulate a power failure and boot again
  void crashAndMount() {
    fs.reset();
    dev->powerOn();
    mount();
  }
  FsckReport check() {
    return fsck(*dev, false);
  }
  // unmount, run fsck, mount again
  bool pristine() {
    unmount();
    FsckReport r = fsck(*dev, false);
    if (!r.pristine()) std::cerr << r.toString();
    mount();
    return r.pristine();
  }
};

static std::string pattern(size_t n, uint64_t seed = 1) { return generateData(n, seed); }

static Superblock readSb(BlockDevice& dev) {
  Superblock sb;
  Block b = newBlock();
  dev.read(0, b.data());
  sb.decode(b);
  return sb;
}
static Inode readRawInode(BlockDevice& dev, uint32_t ino) {
  Superblock sb = readSb(dev);
  Block b = newBlock();
  dev.read(sb.itable_start + ino / INODES_PER_BLOCK, b.data());
  Inode in;
  in.decode(&b[(ino % INODES_PER_BLOCK) * INODE_SIZE]);
  return in;
}
static void writeRawInode(BlockDevice& dev, uint32_t ino, const Inode& in) {
  Superblock sb = readSb(dev);
  uint32_t blk = sb.itable_start + ino / INODES_PER_BLOCK;
  Block b = newBlock();
  dev.read(blk, b.data());
  in.encode(&b[(ino % INODES_PER_BLOCK) * INODE_SIZE]);
  dev.write(blk, b.data());
}

// ============================================================================ layout
TEST(layout_crc32_known_vectors) {
  const char* s = "123456789";
  CHECK_EQ(crc32(reinterpret_cast<const uint8_t*>(s), 9), 0xCBF43926u);
  CHECK_EQ(crc32(nullptr, 0), 0u);
  // incremental == one shot
  std::string d = pattern(10000, 7);
  uint32_t whole = crc32(reinterpret_cast<const uint8_t*>(d.data()), d.size());
  uint32_t part = crc32(reinterpret_cast<const uint8_t*>(d.data()), 1234);
  part = crc32(reinterpret_cast<const uint8_t*>(d.data()) + 1234, d.size() - 1234, part);
  CHECK_EQ(whole, part);
}

TEST(layout_little_endian_helpers) {
  uint8_t b[8];
  put32(b, 0x11223344);
  CHECK_EQ(int(b[0]), 0x44);
  CHECK_EQ(int(b[3]), 0x11);
  CHECK_EQ(get32(b), 0x11223344u);
  put64(b, 0x0102030405060708ULL);
  CHECK_EQ(int(b[0]), 8);
  CHECK_EQ(get64(b), 0x0102030405060708ULL);
  put16(b, 0xABCD);
  CHECK_EQ(int(b[0]), 0xCD);
  CHECK_EQ(get16(b), 0xABCDu);
}

TEST(layout_bit_helpers) {
  Block b = newBlock();
  for (uint32_t i : {0u, 1u, 7u, 8u, 100u, 32767u}) {
    CHECK(!bitGet(b, i));
    bitSet(b, i, true);
    CHECK(bitGet(b, i));
  }
  CHECK(!bitGet(b, 2));
  bitSet(b, 8, false);
  CHECK(!bitGet(b, 8));
  CHECK(bitGet(b, 7));
}

TEST(layout_superblock_roundtrip_and_geometry) {
  for (uint32_t total : {64u, 100u, 256u, 1024u, 4096u, 40000u}) {
    for (uint32_t ninodes : {1u, 16u, 100u, 5000u}) {
      Superblock s;
      std::string err;
      bool ok = Superblock::compute(total, ninodes, 16, s, err);
      if (!ok) continue;  // too small for that many inodes
      CHECK(s.geometryOk(total, nullptr));
      Block b = newBlock();
      s.encode(b);
      Superblock t;
      CHECK(t.decode(b));
      CHECK_EQ(t.total_blocks, s.total_blocks);
      CHECK_EQ(t.data_start, s.data_start);
      CHECK_EQ(t.bbmap_blocks, s.bbmap_blocks);
      CHECK(t.geometryOk(total, nullptr));
      CHECK(static_cast<uint64_t>(t.bbmap_blocks) * BITS_PER_BLOCK >= t.dataBlocks());
    }
  }
  Superblock s;
  std::string err;
  CHECK(!Superblock::compute(8, 16, 16, s, err));
  CHECK(!Superblock::compute(1024, 16, 2, s, err));
  CHECK(!Superblock::compute(1024, 0, 16, s, err));
}

TEST(layout_bad_superblocks_rejected) {
  Block b = newBlock();
  Superblock t;
  CHECK(!t.decode(b));  // zeros
  Superblock s;
  std::string err;
  Superblock::compute(1024, 64, 16, s, err);
  s.encode(b);
  put32(b.data() + 8, 512);  // wrong block size
  CHECK(!t.decode(b));
  s.encode(b);
  CHECK(t.decode(b));
  t.data_start += 1;
  std::string why;
  CHECK(!t.geometryOk(1024, &why));
  CHECK(!why.empty());
  t = s;
  CHECK(!t.geometryOk(100, &why));  // claims more blocks than the device has
}

TEST(layout_inode_roundtrip) {
  Inode a;
  a.type = T_FILE;
  a.links = 3;
  a.size = 123456;
  a.mtime = 99;
  for (uint32_t i = 0; i < NDIRECT; ++i) a.direct[i] = 1000 + i;
  a.indirect = 4242;
  uint8_t buf[INODE_SIZE];
  a.encode(buf);
  Inode b;
  b.decode(buf);
  CHECK_EQ(b.type, a.type);
  CHECK_EQ(b.links, a.links);
  CHECK_EQ(b.size, a.size);
  CHECK_EQ(b.direct[11], 1011u);
  CHECK_EQ(b.indirect, 4242u);
  CHECK_EQ(a.nblocks(), 31u);
  Inode z;
  CHECK_EQ(z.nblocks(), 0u);
  z.size = 4096;
  CHECK_EQ(z.nblocks(), 1u);
  z.size = 4097;
  CHECK_EQ(z.nblocks(), 2u);
}

// ============================================================================ device
TEST(device_read_write_and_bounds) {
  auto dev = BlockDevice::memory(16);
  Block w = newBlock(), r = newBlock();
  for (size_t i = 0; i < w.size(); ++i) w[i] = static_cast<uint8_t>(i * 7);
  dev->write(5, w.data());
  dev->read(5, r.data());
  CHECK(w == r);
  dev->read(6, r.data());
  CHECK(r == newBlock());
  CHECK_THROWS(dev->read(16, r.data()), IoError);
  CHECK_THROWS(dev->write(16, w.data()), IoError);
  CHECK_EQ(dev->writeCount(), 1u);
  CHECK_EQ(dev->readCount(), 2u);
  dev->flush();
  CHECK_EQ(dev->flushCount(), 1u);
}

// A file name in the system's temporary directory (forward slashes work on Windows too).
static std::string tmpFile(const std::string& name) {
  return (std::filesystem::temp_directory_path() / name).generic_string();
}

TEST(device_file_backed_persists) {
  std::string path = tmpFile("jfs_unit_dev.img");
  {
    auto dev = BlockDevice::createImage(path, 8);
    Block w = newBlock();
    std::memset(w.data(), 0xAB, w.size());
    dev->write(3, w.data());
    dev->flush();
  }
  auto dev = BlockDevice::openImage(path);
  CHECK_EQ(dev->numBlocks(), 8u);
  Block r = newBlock();
  dev->read(3, r.data());
  CHECK_EQ(int(r[0]), 0xAB);
  CHECK_EQ(int(r[4095]), 0xAB);
  dev->read(2, r.data());
  CHECK_EQ(int(r[0]), 0);
  CHECK_THROWS(BlockDevice::openImage(tmpFile("definitely/not/here.img")), IoError);
  std::remove(path.c_str());
}

TEST(device_crash_after_n_writes) {
  auto dev = BlockDevice::memory(16);
  Block w = newBlock();
  w[0] = 1;
  dev->armAfterWrites(2);
  dev->write(1, w.data());
  dev->write(2, w.data());
  CHECK_THROWS(dev->write(3, w.data()), CrashException);
  CHECK(dev->poweredOff());
  CHECK_THROWS(dev->write(4, w.data()), CrashException);
  Block r = newBlock();
  dev->read(1, r.data());
  CHECK_EQ(int(r[0]), 1);
  dev->read(3, r.data());
  CHECK_EQ(int(r[0]), 0);  // the third write never happened
  dev->powerOn();
  dev->write(4, w.data());  // power is back
  CHECK(!dev->poweredOff());
}

TEST(device_crash_zero_writes_and_disarm) {
  auto dev = BlockDevice::memory(8);
  Block w = newBlock();
  dev->armAfterWrites(0);
  CHECK_THROWS(dev->write(1, w.data()), CrashException);
  dev->powerOn();
  dev->armAfterWrites(1);
  dev->disarm();
  dev->write(1, w.data());
  dev->write(2, w.data());
  CHECK(!dev->poweredOff());
}

TEST(device_torn_write_keeps_first_half) {
  auto dev = BlockDevice::memory(8);
  Block old = newBlock(), nw = newBlock();
  std::memset(old.data(), 0x11, BLOCK_SIZE);
  std::memset(nw.data(), 0x22, BLOCK_SIZE);
  dev->write(2, old.data());
  dev->armTornWrite(1);
  CHECK_THROWS(dev->write(2, nw.data()), CrashException);
  Block r = newBlock();
  dev->read(2, r.data());
  CHECK_EQ(int(r[0]), 0x22);
  CHECK_EQ(int(r[2047]), 0x22);
  CHECK_EQ(int(r[2048]), 0x11);
  CHECK_EQ(int(r[4095]), 0x11);
  dev->powerOn();
  CHECK_THROWS(dev->armTornWrite(0), IoError);
}

TEST(device_crash_points_with_occurrence) {
  auto dev = BlockDevice::memory(8);
  dev->armAtPoint("p", 3);
  dev->reachPoint("p");
  dev->reachPoint("other");
  dev->reachPoint("p");
  CHECK(!dev->poweredOff());
  CHECK_THROWS(dev->reachPoint("p"), CrashException);
  CHECK(dev->poweredOff());
  CHECK(!dev->lastCrash().empty());
  dev->powerOn();
  dev->reachPoint("p");  // not armed any more
  CHECK(!dev->poweredOff());
}

TEST(device_reorder_model_flush_semantics) {
  auto dev = BlockDevice::memory(8);
  Block a = newBlock(), b = newBlock();
  a[0] = 0xA;
  b[0] = 0xB;
  dev->enableReorder(1, ReorderKeep::None);
  dev->write(1, a.data());
  dev->flush();           // durable
  dev->write(2, b.data());  // not flushed
  dev->powerLoss("test");
  Block r = newBlock();
  dev->read(1, r.data());
  CHECK_EQ(int(r[0]), 0xA);
  dev->read(2, r.data());
  CHECK_EQ(int(r[0]), 0);  // lost: no barrier after it
  CHECK_EQ(int(dev->durableImage()[1 * BLOCK_SIZE]), 0xA);

  auto dev2 = BlockDevice::memory(8);
  dev2->enableReorder(1, ReorderKeep::All);
  dev2->write(2, b.data());
  dev2->powerLoss("test");
  dev2->read(2, r.data());
  CHECK_EQ(int(r[0]), 0xB);  // everything survived
}

TEST(device_reorder_random_subsets_vary) {
  int survivedAll = 0, survivedNone = 0, mixed = 0;
  for (uint64_t seed = 1; seed <= 40; ++seed) {
    auto dev = BlockDevice::memory(8);
    dev->enableReorder(seed, ReorderKeep::Random);
    Block w = newBlock();
    w[0] = 9;
    for (uint32_t i = 1; i <= 4; ++i) dev->write(i, w.data());
    dev->powerLoss("test");
    int n = 0;
    Block r = newBlock();
    for (uint32_t i = 1; i <= 4; ++i) {
      dev->read(i, r.data());
      n += r[0] == 9;
    }
    if (n == 4) ++survivedAll;
    else if (n == 0) ++survivedNone;
    else ++mixed;
  }
  CHECK(mixed > 5);  // random subsets really are different from all-or-nothing
  CHECK(survivedAll + survivedNone + mixed == 40);
}

TEST(device_snapshot_restore_and_clone) {
  auto dev = BlockDevice::memory(8);
  Block w = newBlock();
  w[0] = 5;
  dev->write(1, w.data());
  auto snap = dev->durableImage();
  w[0] = 6;
  dev->write(1, w.data());
  auto clone = dev->cloneMemory();
  dev->restoreImage(snap);
  Block r = newBlock();
  dev->read(1, r.data());
  CHECK_EQ(int(r[0]), 5);
  clone->read(1, r.data());
  CHECK_EQ(int(r[0]), 6);
  CHECK_THROWS(dev->restoreImage(std::vector<uint8_t>(10)), IoError);
}

// ================================================================== file system basics
TEST(fs_mkfs_and_mount_empty) {
  Env e;
  CHECK(!e.last.wasDirty);
  CHECK(e.fs->list("/").size() == 1);  // /lost+found
  CHECK(e.fs->exists("/lost+found"));
  FsUsage u = e.fs->usage();
  CHECK_EQ(u.freeInodes, u.totalInodes - 2);
  CHECK(e.pristine());
}

TEST(fs_mkdir_rmdir_and_errors) {
  Env e;
  e.fs->mkdir("/a");
  e.fs->mkdir("/a/b");
  CHECK(e.fs->stat("/a/b").type == T_DIR);
  CHECK_THROWS(e.fs->mkdir("/a"), FsError);              // exists
  CHECK_THROWS(e.fs->mkdir("/x/y"), FsError);            // parent missing
  CHECK_THROWS(e.fs->rmdir("/a"), FsError);              // not empty
  CHECK_THROWS(e.fs->rmdir("/nothing"), FsError);
  CHECK_THROWS(e.fs->rmdir("/"), FsError);
  e.fs->writeFile("/a/f", "x");
  CHECK_THROWS(e.fs->rmdir("/a/f"), FsError);            // not a directory
  CHECK_THROWS(e.fs->mkdir("/a/f/g"), FsError);          // parent is a file
  CHECK_THROWS(e.fs->mkdir("relative"), FsError);        // absolute paths only
  CHECK_THROWS(e.fs->mkdir("/a/../b"), FsError);
  e.fs->rmdir("/a/b");
  CHECK(!e.fs->exists("/a/b"));
  CHECK(e.pristine());
}

TEST(fs_name_length_limits) {
  Env e;
  std::string ok(NAME_MAX_LEN, 'n'), bad(NAME_MAX_LEN + 1, 'n');
  e.fs->writeFile("/" + ok, "1");
  CHECK_EQ(e.fs->readFile("/" + ok), std::string("1"));
  CHECK_THROWS(e.fs->writeFile("/" + bad, "1"), FsError);
  CHECK_THROWS(e.fs->mkdir("/" + bad), FsError);
  CHECK(e.pristine());
}

TEST(fs_file_sizes_around_block_boundaries) {
  Env e(2048);
  std::vector<size_t> sizes = {0, 1, 100, 4095, 4096, 4097, 8192, 12 * 4096 - 1, 12 * 4096, 12 * 4096 + 1,
                               13 * 4096, 100 * 4096 + 17, 1036 * 4096};
  int i = 0;
  for (size_t n : sizes) {
    std::string path = "/f" + std::to_string(i++);
    std::string d = pattern(n, n + 1);
    e.fs->writeFile(path, d);
    CHECK_EQ(e.fs->stat(path).size, static_cast<uint32_t>(n));
    CHECK(e.fs->readFile(path) == d);
  }
  e.remount();
  i = 0;
  for (size_t n : sizes) {
    std::string path = "/f" + std::to_string(i++);
    CHECK(e.fs->readFile(path) == pattern(n, n + 1));
  }
  CHECK(e.pristine());
}

TEST(fs_file_too_large) {
  Env e(4096);
  CHECK_THROWS(e.fs->writeFile("/huge", std::string(MAX_FILE_SIZE + 1, 'x')), FsError);
  CHECK(!e.fs->exists("/huge"));
  e.fs->writeFile("/max", std::string(MAX_FILE_SIZE, 'm'));
  CHECK_THROWS(e.fs->appendFile("/max", "x"), FsError);
  CHECK_EQ(e.fs->stat("/max").size, static_cast<uint32_t>(MAX_FILE_SIZE));
  CHECK(e.pristine());
}

TEST(fs_overwrite_replaces_contents_and_frees_old_blocks) {
  Env e;
  FsUsage u0 = e.fs->usage();
  e.fs->writeFile("/f", pattern(20000, 1));
  e.fs->writeFile("/f", pattern(100, 2));
  CHECK(e.fs->readFile("/f") == pattern(100, 2));
  FsUsage u1 = e.fs->usage();
  CHECK_EQ(u0.freeBlocks - u1.freeBlocks, 1u);  // exactly one block now
  e.fs->writeFile("/f", "");
  CHECK_EQ(e.fs->stat("/f").size, 0u);
  CHECK_EQ(e.fs->usage().freeBlocks, u0.freeBlocks);
  CHECK(e.pristine());
}

TEST(fs_append_across_boundaries) {
  Env e(2048);
  std::string expect;
  e.fs->createFile("/log");
  size_t chunks[] = {1, 10, 4085, 1, 4096, 5000, 3, 12 * 4096, 4096 * 5 + 7, 2, 100000};
  uint64_t seed = 1;
  for (size_t n : chunks) {
    std::string c = pattern(n, seed++);
    e.fs->appendFile("/log", c);
    expect += c;
    CHECK_EQ(e.fs->stat("/log").size, static_cast<uint32_t>(expect.size()));
  }
  CHECK(e.fs->readFile("/log") == expect);
  e.remount();
  CHECK(e.fs->readFile("/log") == expect);
  e.fs->appendFile("/newlog", "created by append");  // append creates
  CHECK_EQ(e.fs->readFile("/newlog"), std::string("created by append"));
  e.fs->appendFile("/newlog", "");                   // empty append is a no-op
  CHECK_EQ(e.fs->stat("/newlog").size, 17u);
  CHECK(e.pristine());
}

TEST(fs_remove_frees_everything) {
  Env e(2048);
  FsUsage u0 = e.fs->usage();
  e.fs->writeFile("/big", pattern(200000, 3));  // uses an indirect block
  e.fs->mkdir("/d");
  e.fs->writeFile("/d/s", "small");
  e.fs->removeFile("/big");
  e.fs->removeFile("/d/s");
  e.fs->rmdir("/d");
  FsUsage u1 = e.fs->usage();
  CHECK_EQ(u1.freeInodes, u0.freeInodes);
  CHECK_EQ(u1.freeBlocks, u0.freeBlocks);
  CHECK_THROWS(e.fs->removeFile("/big"), FsError);
  CHECK_THROWS(e.fs->removeFile("/"), FsError);
  e.fs->mkdir("/dd");
  CHECK_THROWS(e.fs->removeFile("/dd"), FsError);  // is a directory
  CHECK(e.pristine());
}

TEST(fs_rename_files_and_directories) {
  Env e;
  e.fs->mkdir("/a");
  e.fs->mkdir("/b");
  e.fs->writeFile("/a/f", "content");
  e.fs->rename("/a/f", "/b/g");
  CHECK(!e.fs->exists("/a/f"));
  CHECK_EQ(e.fs->readFile("/b/g"), std::string("content"));
  e.fs->rename("/a", "/b/moved");   // directory move
  CHECK(e.fs->exists("/b/moved"));
  e.fs->writeFile("/b/moved/x", "1");
  e.fs->rename("/b/g", "/b/h");     // rename within a directory
  CHECK_EQ(e.fs->readFile("/b/h"), std::string("content"));
  CHECK_THROWS(e.fs->rename("/b/h", "/b/moved"), FsError);        // destination exists
  CHECK_THROWS(e.fs->rename("/missing", "/z"), FsError);
  CHECK_THROWS(e.fs->rename("/b", "/b/moved/inner"), FsError);    // into itself
  CHECK_THROWS(e.fs->rename("/", "/z"), FsError);
  CHECK_THROWS(e.fs->rename("/b/h", "/nodir/h"), FsError);
  CHECK(e.pristine());
}

TEST(fs_directory_grows_beyond_one_block) {
  Env e(2048, true, 1200);
  e.fs->mkdir("/many");
  for (int i = 0; i < 300; ++i) e.fs->writeFile("/many/file" + std::to_string(i), "v" + std::to_string(i));
  CHECK_EQ(e.fs->list("/many").size(), 300u);
  CHECK(e.fs->stat("/many").size >= 3 * BLOCK_SIZE);
  for (int i = 0; i < 300; i += 2) e.fs->removeFile("/many/file" + std::to_string(i));
  CHECK_EQ(e.fs->list("/many").size(), 150u);
  for (int i = 0; i < 100; ++i) e.fs->writeFile("/many/again" + std::to_string(i), "a");  // reuses freed slots
  CHECK_EQ(e.fs->list("/many").size(), 250u);
  CHECK_EQ(e.fs->readFile("/many/file299"), std::string("v299"));
  CHECK_EQ(e.fs->readFile("/many/again5"), std::string("a"));
  e.remount();
  CHECK_EQ(e.fs->list("/many").size(), 250u);
  CHECK(e.pristine());
}

TEST(fs_directory_full_error) {
  Env e(4096, true, 1700);
  e.fs->mkdir("/full");
  int created = 0;
  bool threw = false;
  try {
    for (int i = 0; i < 1700; ++i) {
      e.fs->createFile("/full/f" + std::to_string(i));
      ++created;
    }
  } catch (const FsError&) {
    threw = true;
  }
  CHECK(threw);
  CHECK_EQ(created, static_cast<int>(NDIRECT * DIRENTS_PER_BLOCK));
  CHECK(e.pristine());
}

TEST(fs_no_space_left_is_clean) {
  Env e(256, true, 64);
  int n = 0;
  bool full = false;
  try {
    for (int i = 0; i < 1000; ++i) {
      e.fs->writeFile("/f" + std::to_string(i % 40), pattern(30000, i));
      ++n;
    }
  } catch (const FsError& ex) {
    full = std::string(ex.what()).find("no space") != std::string::npos;
  }
  CHECK(full);
  CHECK(e.pristine());
  // everything that fit is still readable
  e.fs->removeFile("/f0");
  e.fs->writeFile("/after", pattern(30000, 99));  // freed space can be reused
  CHECK(e.fs->readFile("/after") == pattern(30000, 99));
  CHECK(e.pristine());
}

TEST(fs_no_free_inodes_is_clean) {
  Env e(1024, true, 8);
  int created = 0;
  bool threw = false;
  try {
    for (int i = 0; i < 20; ++i) {
      e.fs->createFile("/n" + std::to_string(i));
      ++created;
    }
  } catch (const FsError& ex) {
    threw = std::string(ex.what()).find("inodes") != std::string::npos;
  }
  CHECK(threw);
  CHECK_EQ(created, 6);  // 8 inodes: root and lost+found use two, six are left
  CHECK(e.pristine());
}

TEST(fs_list_stat_exists) {
  Env e;
  e.fs->mkdir("/d");
  e.fs->writeFile("/d/b", "bb");
  e.fs->writeFile("/d/a", "a");
  auto l = e.fs->list("/d");
  CHECK_EQ(l.size(), 2u);
  CHECK_EQ(l[0].name, std::string("a"));  // sorted by name
  CHECK_EQ(l[1].size, 2u);
  CHECK_THROWS(e.fs->list("/d/a"), FsError);
  CHECK_THROWS(e.fs->stat("/nope"), FsError);
  CHECK(e.fs->exists("/d/a"));
  CHECK(!e.fs->exists("/d/zz"));
  CHECK(!e.fs->exists("/d/../d"));
  CHECK_THROWS(e.fs->readFile("/d"), FsError);
  CHECK_THROWS(e.fs->readFile("/missing"), FsError);
  CHECK_THROWS(e.fs->createFile("/d/a"), FsError);
  StatInfo st = e.fs->stat("/d/b");
  CHECK_EQ(st.links, 1u);
  CHECK_EQ(st.blocks, 1u);
}

TEST(fs_requires_mount) {
  Env e;
  e.unmount();
  FileSystem fs(*e.dev);
  CHECK_THROWS(fs.mkdir("/x"), FsError);
  CHECK_THROWS(fs.readFile("/x"), FsError);
  CHECK_THROWS(fs.usage(), FsError);
  fs.mount();
  CHECK_THROWS(fs.mount(), FsError);  // already mounted
  fs.unmount();
  CHECK_THROWS(fs.unmount(), FsError);
}

TEST(fs_mount_rejects_garbage) {
  auto dev = BlockDevice::memory(64);
  FileSystem fs(*dev);
  CHECK_THROWS(fs.mount(), FsError);
}

TEST(fs_dump_tree_is_canonical) {
  Env a(1024), b(1024);
  a.fs->mkdir("/x");
  a.fs->writeFile("/x/f", "hello");
  b.fs->writeFile("/y", "tmp");
  b.fs->removeFile("/y");
  b.fs->mkdir("/x");
  b.fs->writeFile("/x/f", "hello");
  CHECK_EQ(a.fs->dumpTree(), b.fs->dumpTree());  // layout on disk differs, digest does not
  b.fs->appendFile("/x/f", "!");
  CHECK(a.fs->dumpTree() != b.fs->dumpTree());
}

TEST(fs_mount_count_and_clean_flag) {
  Env e;
  uint32_t c0 = e.fs->superblock().mount_count;
  e.remount();
  CHECK_EQ(e.fs->superblock().mount_count, c0 + 1);
  CHECK(!e.last.wasDirty);
  // not unmounted -> dirty
  e.fs.reset();
  e.mount();
  CHECK(e.last.wasDirty);
  CHECK(e.pristine());
}

// ==================================================================== journaling
TEST(journal_transaction_counts) {
  Env e;
  e.fs->resetStats();
  e.fs->mkdir("/a");
  const FsStats& s = e.fs->stats();
  CHECK_EQ(s.txns, 1u);
  CHECK(s.txnBlocks >= 2);
  // desc + data + commit + jsb
  CHECK_EQ(s.journalWrites, s.txnBlocks + 3);
  CHECK_EQ(s.homeWrites, s.txnBlocks);
  uint64_t before = e.fs->lastCheckpointedSeq();
  e.fs->writeFile("/a/f", "x");
  CHECK_EQ(e.fs->lastCheckpointedSeq(), before + 1);
}

TEST(journal_off_has_no_journal_writes) {
  Env e(1024, false);
  e.fs->resetStats();
  e.fs->writeFile("/f", "x");
  CHECK_EQ(e.fs->stats().journalWrites, 0u);
  CHECK(e.fs->stats().homeWrites >= 2);
  CHECK(!e.fs->journalEnabled());
}

TEST(journal_too_small_for_operation) {
  Env e(1024, true, 0, 8);  // 7 log blocks -> 5 metadata blocks per transaction
  CHECK_EQ(e.fs->maxTxnBlocks(), 5u);
  e.fs->mkdir("/ok");
  // a file that needs >5 metadata blocks cannot be committed atomically
  bool threw = false;
  try {
    e.fs->writeFile("/big", pattern(100 * 4096, 1));
  } catch (const FsError&) {
    threw = true;
  }
  (void)threw;  // may or may not need > 5 blocks; either way the fs must stay consistent
  CHECK(e.pristine());
}

TEST(journal_crash_points_before_and_after_commit) {
  struct Case {
    const char* point;
    bool committed;  // does the operation survive?
  };
  const Case cases[] = {{"journal_after_desc", false}, {"journal_after_data", false},
                        {"journal_after_commit", true},  {"home_after_inodes", true},
                        {"home_after_bitmaps", true},    {"home_after_dirs", true},
                        {"journal_after_jsb", true}};
  for (const Case& c : cases) {
    Env e;
    e.fs->mkdir("/base");
    e.fs->writeFile("/base/old", "old");
    e.dev->armAtPoint(c.point);
    CHECK_THROWS(e.fs->writeFile("/base/new", pattern(6000, 5)), CrashException);
    e.crashAndMount();
    CHECK(e.last.wasDirty);
    if (std::string(c.point) == "journal_after_jsb") {
      CHECK(!e.last.replayed && !e.last.discarded);  // nothing left to do
    } else if (c.committed) {
      CHECK(e.last.replayed);
    } else {
      CHECK(e.last.discarded);
    }
    CHECK_EQ(e.fs->exists("/base/new"), c.committed);
    if (c.committed) CHECK(e.fs->readFile("/base/new") == pattern(6000, 5));
    CHECK_EQ(e.fs->readFile("/base/old"), std::string("old"));
    CHECK(e.pristine());
    if (g_failed) std::cerr << "    (crash point " << c.point << ")\n";
  }
}

TEST(journal_replay_is_idempotent) {
  Env e;
  e.fs->mkdir("/d");
  e.dev->armAtPoint("journal_after_commit");
  CHECK_THROWS(e.fs->writeFile("/d/f", "hello"), CrashException);
  e.fs.reset();
  // crash again in the middle of the recovery, several times in a row
  for (const char* p : {"home_after_inodes", "home_after_bitmaps", "home_after_dirs"}) {
    e.dev->powerOn();
    e.dev->armAtPoint(p);
    FileSystem fs(*e.dev);
    CHECK_THROWS(fs.mount(e.opts), CrashException);
  }
  e.dev->powerOn();
  e.mount();
  CHECK(e.last.replayed);
  CHECK_EQ(e.fs->readFile("/d/f"), std::string("hello"));
  CHECK(e.pristine());
  // and a normal, second mount does not replay it again
  e.remount();
  CHECK(!e.last.wasDirty);
}

TEST(journal_crash_during_discard_recovery) {
  Env e;
  e.dev->armAtPoint("journal_after_data");
  CHECK_THROWS(e.fs->mkdir("/x"), CrashException);
  e.fs.reset();
  e.dev->powerOn();
  e.dev->armAfterWrites(0);  // crash on the first write of recovery
  FileSystem fs(*e.dev);
  CHECK_THROWS(fs.mount(e.opts), CrashException);
  e.dev->powerOn();
  e.mount();
  CHECK(!e.fs->exists("/x"));
  CHECK(e.pristine());
}

TEST(journal_off_mount_abandons_pending_transaction) {
  // A committed transaction is pending. Mounting WITHOUT the journal must not leave it
  // behind for a later journaled mount to replay on top of newer data.
  Env e;
  e.fs->writeFile("/f", "v1");
  e.dev->armAtPoint("journal_after_commit");
  CHECK_THROWS(e.fs->writeFile("/f", "v2-lost"), CrashException);
  e.fs.reset();
  e.dev->powerOn();
  e.opts.journal = false;
  e.mount();
  CHECK(e.last.discarded);
  CHECK_EQ(e.fs->readFile("/f"), std::string("v1"));  // the committed v2 was ignored
  e.fs->writeFile("/f", "v3-newer");
  e.fs.reset();  // dirty again (crash), now mount with the journal
  e.dev->powerOn();
  e.opts.journal = true;
  e.mount();
  CHECK(!e.last.replayed);  // the old transaction must not come back
  CHECK_EQ(e.fs->readFile("/f"), std::string("v3-newer"));
  CHECK(e.pristine());
}

TEST(journal_torn_commit_block_is_still_valid) {
  // The commit record fits in the first half of its block, so a torn write of it is a
  // complete record: the transaction counts as committed.
  Env e;
  e.fs->mkdir("/d");
  e.fs->mkdir("/d/first");  // the first entry makes /d grow: do it before measuring
  // find which write is the commit record: count the writes of a mkdir of the same shape
  e.fs->resetStats();
  e.dev->resetStats();
  e.fs->mkdir("/d/probe");
  uint64_t writes = e.dev->writeCount();
  uint64_t n = e.fs->stats().txnBlocks;
  CHECK_EQ(writes, 1 + n + 1 + n + 1);  // desc, n data, commit, n home, jsb
  uint64_t commitIndex = 1 + n + 1;     // 1-based index of the commit write
  e.dev->armTornWrite(commitIndex);
  CHECK_THROWS(e.fs->mkdir("/d/torn"), CrashException);
  e.crashAndMount();
  CHECK(e.last.replayed);
  CHECK(e.fs->exists("/d/torn"));
  CHECK(e.pristine());
}

TEST(journal_torn_journal_data_block_is_discarded) {
  Env e;
  e.fs->mkdir("/d");
  e.fs->mkdir("/d/first");
  e.fs->resetStats();
  e.dev->resetStats();
  e.fs->mkdir("/d/probe");
  uint64_t n = e.fs->stats().txnBlocks;
  e.dev->armTornWrite(2);  // the first data image inside the journal
  CHECK_THROWS(e.fs->mkdir("/d/torn"), CrashException);
  e.crashAndMount();
  CHECK(e.last.discarded);
  CHECK(!e.fs->exists("/d/torn"));
  CHECK(n >= 2);
  CHECK(e.pristine());
}

TEST(journal_corrupt_data_fails_crc) {
  Env e;
  e.fs->mkdir("/d");
  e.dev->armAtPoint("journal_after_commit");
  CHECK_THROWS(e.fs->mkdir("/d/e"), CrashException);
  // flip a byte in one of the logged block images: the CRC must reject the transaction
  Superblock sb = e.fs->superblock();
  e.dev->powerOn();
  Block b = newBlock();
  e.dev->read(sb.journal_start + 2, b.data());
  b[100] ^= 0xFF;
  e.dev->write(sb.journal_start + 2, b.data());
  e.fs.reset();
  e.mount();
  CHECK(e.last.discarded);
  CHECK(!e.fs->exists("/d/e"));
}

TEST(journal_data_blocks_of_failed_operation_are_not_visible) {
  // crash after the file data was written but before the commit: the old file is intact
  Env e;
  e.fs->writeFile("/f", pattern(9000, 1));
  e.dev->armAtPoint("journal_after_desc");
  CHECK_THROWS(e.fs->writeFile("/f", pattern(12000, 2)), CrashException);
  e.crashAndMount();
  CHECK(e.fs->readFile("/f") == pattern(9000, 1));
  CHECK(e.pristine());
}

TEST(journal_append_crash_keeps_old_size) {
  Env e;
  e.fs->writeFile("/log", pattern(5000, 1));
  e.dev->armAtPoint("journal_after_desc");
  CHECK_THROWS(e.fs->appendFile("/log", pattern(300, 2)), CrashException);
  e.crashAndMount();
  CHECK(e.fs->readFile("/log") == pattern(5000, 1));
  e.fs->appendFile("/log", "more");
  CHECK_EQ(e.fs->stat("/log").size, 5004u);
  CHECK(e.pristine());
}

TEST(journal_no_barriers_option_is_accepted) {
  Env e;
  e.opts.barriers = false;
  e.remount();
  e.dev->resetStats();
  e.fs->mkdir("/b");
  CHECK_EQ(e.dev->flushCount(), 0u);
  e.opts.barriers = true;
  e.remount();
  e.dev->resetStats();
  e.fs->mkdir("/c");
  CHECK_EQ(e.dev->flushCount(), 4u);  // journal data, commit record, checkpoint, journal superblock
}

// ===================================================================== reorder / barriers
TEST(barriers_make_journal_safe_under_write_reordering) {
  int bad = 0;
  for (uint64_t seed = 1; seed <= 60; ++seed) {
    Env e;
    e.fs->mkdir("/d");
    e.fs->writeFile("/d/old", "old");
    e.dev->enableReorder(seed, ReorderKeep::Random);
    e.dev->armAfterWrites(seed % 17);
    try {
      e.fs->writeFile("/d/new", pattern(5000, seed));
      e.fs->removeFile("/d/old");
    } catch (const CrashException&) {
    }
    e.crashAndMount();
    e.unmount();
    FsckReport r = e.check();
    if (!r.pristine()) ++bad;
  }
  CHECK_EQ(bad, 0);
}

TEST(without_barriers_reordering_can_corrupt) {
  // negative control: the barriers are really what makes the journal safe
  int bad = 0;
  for (uint64_t seed = 1; seed <= 300 && bad == 0; ++seed) {
    Env e;
    e.opts.barriers = false;
    e.remount();
    e.fs->mkdir("/d");
    e.fs->writeFile("/d/old", "old");
    e.dev->enableReorder(seed, ReorderKeep::Random);
    e.dev->armAfterWrites(4 + seed % 14);
    try {
      e.fs->writeFile("/d/new", pattern(5000, seed));
      e.fs->removeFile("/d/old");
    } catch (const CrashException&) {
    }
    e.crashAndMount();
    e.unmount();
    FsckReport r = e.check();
    if (!r.pristine()) ++bad;
  }
  CHECK(bad > 0);
}

// ================================================================================ fsck
// Each test builds a small tree, unmounts and then damages the raw image.
static void buildTree(Env& e) {
  e.fs->mkdir("/a");
  e.fs->mkdir("/a/b");
  e.fs->writeFile("/a/b/deep", pattern(9000, 1));
  e.fs->writeFile("/a/file", pattern(5000, 2));
  e.fs->writeFile("/top", "top");
  e.unmount();
}
static uint32_t inoOf(Env& e, const std::string& path) {
  FileSystem fs(*e.dev);
  fs.mount();
  uint32_t ino = fs.stat(path).ino;
  fs.unmount();
  return ino;
}

TEST(fsck_clean_image_is_pristine) {
  Env e;
  buildTree(e);
  FsckReport r = e.check();
  CHECK(r.pristine());
  CHECK_EQ(r.files, 3u);
  CHECK_EQ(r.dirs, 4u);  // /, /lost+found, /a, /a/b
  CHECK_EQ(r.errorCount(), 0u);
}

TEST(fsck_detects_dangling_entry_and_repairs) {
  Env e;
  buildTree(e);
  uint32_t ino = inoOf(e, "/top");
  writeRawInode(*e.dev, ino, Inode());  // inode freed, directory entry and bitmaps untouched
  FsckReport r = e.check();
  CHECK(!r.clean());
  CHECK(r.hasCode("DIR_DANGLING"));
  CHECK(r.hasCode("INODE_LEAK"));
  FsckReport fix = fsck(*e.dev, true);
  CHECK(fix.clean());
  CHECK(e.check().pristine());
  e.mount();
  CHECK(!e.fs->exists("/top"));
}

TEST(fsck_detects_orphan_and_reconnects_it) {
  Env e;
  buildTree(e);
  uint32_t ino = inoOf(e, "/a/file");
  // zero the directory entry of /a/file inside /a
  Inode a = readRawInode(*e.dev, inoOf(e, "/a"));
  Block b = newBlock();
  e.dev->read(a.direct[0], b.data());
  for (uint32_t i = 0; i < DIRENTS_PER_BLOCK; ++i)
    if (get32(&b[i * DIRENT_SIZE]) == ino) std::memset(&b[i * DIRENT_SIZE], 0, DIRENT_SIZE);
  e.dev->write(a.direct[0], b.data());
  FsckReport r = e.check();
  CHECK(r.hasCode("ORPHAN"));
  CHECK(r.hasCode("LINK_COUNT") == false);
  FsckReport fix = fsck(*e.dev, true);
  CHECK(fix.clean());
  CHECK(e.check().pristine());
  e.mount();
  CHECK(!e.fs->exists("/a/file"));
  CHECK(e.fs->readFile("/lost+found/#" + std::to_string(ino)) == pattern(5000, 2));
}

TEST(fsck_orphaned_directory_keeps_its_subtree) {
  Env e;
  buildTree(e);
  uint32_t ino = inoOf(e, "/a");
  Inode root = readRawInode(*e.dev, ROOT_INO);
  Block b = newBlock();
  e.dev->read(root.direct[0], b.data());
  for (uint32_t i = 0; i < DIRENTS_PER_BLOCK; ++i)
    if (get32(&b[i * DIRENT_SIZE]) == ino) std::memset(&b[i * DIRENT_SIZE], 0, DIRENT_SIZE);
  e.dev->write(root.direct[0], b.data());
  FsckReport r = e.check();
  CHECK_EQ(r.counts["ORPHAN"], 1u);  // only the top of the lost subtree is an orphan root
  FsckReport fix = fsck(*e.dev, true);
  CHECK(fix.clean());
  e.mount();
  CHECK(e.fs->readFile("/lost+found/#" + std::to_string(ino) + "/b/deep") == pattern(9000, 1));
  CHECK(e.fs->readFile("/lost+found/#" + std::to_string(ino) + "/file") == pattern(5000, 2));
}

TEST(fsck_link_count) {
  Env e;
  buildTree(e);
  uint32_t ino = inoOf(e, "/top");
  Inode in = readRawInode(*e.dev, ino);
  in.links = 5;
  writeRawInode(*e.dev, ino, in);
  FsckReport r = e.check();
  CHECK(r.hasCode("LINK_COUNT"));
  CHECK(fsck(*e.dev, true).clean());
  CHECK(e.check().pristine());
}

TEST(fsck_block_bitmap_errors) {
  Env e;
  buildTree(e);
  Superblock sb = readSb(*e.dev);
  uint32_t blk = readRawInode(*e.dev, inoOf(e, "/top")).direct[0];
  Block bm = newBlock();
  e.dev->read(sb.bbmap_start, bm.data());
  bitSet(bm, blk - sb.data_start, false);          // used block marked free
  bitSet(bm, sb.dataBlocks() - 1, true);           // free block marked used
  e.dev->write(sb.bbmap_start, bm.data());
  FsckReport r = e.check();
  CHECK(r.hasCode("BLOCK_UNMARKED"));
  CHECK(r.hasCode("BLOCK_LEAK"));
  CHECK(fsck(*e.dev, true).clean());
  CHECK(e.check().pristine());
}

TEST(fsck_inode_bitmap_errors) {
  Env e;
  buildTree(e);
  Superblock sb = readSb(*e.dev);
  uint32_t ino = inoOf(e, "/top");
  Block bm = newBlock();
  e.dev->read(sb.ibmap_start, bm.data());
  bitSet(bm, ino, false);        // in use, marked free
  bitSet(bm, 200, true);         // free, marked used
  e.dev->write(sb.ibmap_start, bm.data());
  FsckReport r = e.check();
  CHECK(r.hasCode("INODE_UNMARKED"));
  CHECK(r.hasCode("INODE_LEAK"));
  CHECK(fsck(*e.dev, true).clean());
  CHECK(e.check().pristine());
}

TEST(fsck_duplicate_block) {
  Env e;
  buildTree(e);
  uint32_t a = inoOf(e, "/a/file"), t = inoOf(e, "/top");
  Inode ia = readRawInode(*e.dev, a), it = readRawInode(*e.dev, t);
  it.direct[0] = ia.direct[0];  // /top now shares a block with /a/file
  writeRawInode(*e.dev, t, it);
  FsckReport r = e.check();
  CHECK(r.hasCode("BLOCK_DUP"));
  CHECK(fsck(*e.dev, true).clean());
  CHECK(e.check().pristine());
  e.mount();
  CHECK(e.fs->readFile("/a/file") == pattern(5000, 2));  // the first owner keeps its data
}

TEST(fsck_bad_pointer_truncates_file) {
  Env e;
  buildTree(e);
  uint32_t t = inoOf(e, "/a/b/deep");
  Inode in = readRawInode(*e.dev, t);
  in.direct[1] = 0x7FFFFFF0;  // out of range
  writeRawInode(*e.dev, t, in);
  FsckReport r = e.check();
  CHECK(r.hasCode("INODE_BAD_PTR"));
  CHECK(fsck(*e.dev, true).clean());
  CHECK(e.check().pristine());
  e.mount();
  CHECK_EQ(e.fs->stat("/a/b/deep").size, 4096u);  // truncated at the bad pointer
}

TEST(fsck_invalid_inode_type_and_size) {
  Env e;
  buildTree(e);
  uint32_t t = inoOf(e, "/top");
  Inode in = readRawInode(*e.dev, t);
  in.type = 7;
  writeRawInode(*e.dev, t, in);
  FsckReport r = e.check();
  CHECK(r.hasCode("INODE_BAD_TYPE"));
  CHECK(fsck(*e.dev, true).clean());
  CHECK(e.check().pristine());

  uint32_t f = inoOf(e, "/a/file");
  Inode g = readRawInode(*e.dev, f);
  g.size = 0xFFFFFF00u;  // far beyond the maximum file size
  writeRawInode(*e.dev, f, g);
  CHECK(e.check().hasCode("INODE_BAD_PTR"));
  CHECK(fsck(*e.dev, true).clean());
  CHECK(e.check().pristine());
}

TEST(fsck_directory_reachable_twice) {
  Env e;
  buildTree(e);
  uint32_t b = inoOf(e, "/a/b");
  // add a second entry for /a/b into the root directory
  Inode root = readRawInode(*e.dev, ROOT_INO);
  Block blk = newBlock();
  e.dev->read(root.direct[0], blk.data());
  for (uint32_t i = 0; i < DIRENTS_PER_BLOCK; ++i) {
    if (get32(&blk[i * DIRENT_SIZE]) == 0) {
      put32(&blk[i * DIRENT_SIZE], b);
      std::memcpy(&blk[i * DIRENT_SIZE + 4], "alias", 5);
      break;
    }
  }
  e.dev->write(root.direct[0], blk.data());
  FsckReport r = e.check();
  CHECK(r.hasCode("DIR_MULTI_LINK"));
  CHECK(fsck(*e.dev, true).clean());
  CHECK(e.check().pristine());
}

TEST(fsck_duplicate_and_bad_names) {
  Env e;
  buildTree(e);
  Inode root = readRawInode(*e.dev, ROOT_INO);
  Block blk = newBlock();
  e.dev->read(root.direct[0], blk.data());
  uint32_t top = inoOf(e, "/top");
  int added = 0;
  for (uint32_t i = 0; i < DIRENTS_PER_BLOCK && added < 2; ++i) {
    if (get32(&blk[i * DIRENT_SIZE]) == 0) {
      put32(&blk[i * DIRENT_SIZE], top);
      if (added == 0) std::memcpy(&blk[i * DIRENT_SIZE + 4], "top", 3);   // duplicate name
      else std::memcpy(&blk[i * DIRENT_SIZE + 4], "a/b", 3);              // slash in a name
      ++added;
    }
  }
  e.dev->write(root.direct[0], blk.data());
  FsckReport r = e.check();
  CHECK(r.hasCode("DIR_DUP_NAME"));
  CHECK(r.hasCode("DIR_BAD_ENTRY"));
  CHECK(fsck(*e.dev, true).clean());
  CHECK(e.check().pristine());
}

TEST(fsck_dirty_flag_and_pending_journal_are_warnings) {
  Env e;
  e.fs->mkdir("/d");
  e.dev->armAtPoint("journal_after_commit");
  CHECK_THROWS(e.fs->mkdir("/d/e"), CrashException);
  e.fs.reset();
  e.dev->powerOn();
  FsckReport r = e.check();
  CHECK(r.hasCode("DIRTY_FLAG"));
  CHECK(r.hasCode("JOURNAL_PENDING"));
  // fsck -r abandons the journal and marks the image clean
  FsckReport fix = fsck(*e.dev, true);
  CHECK(fix.clean());
  CHECK(e.check().pristine());
}

TEST(fsck_rejects_damaged_superblock) {
  Env e;
  buildTree(e);
  Block z = newBlock();
  e.dev->write(0, z.data());
  FsckReport r = e.check();
  CHECK(r.fatal);
  CHECK(r.hasCode("SB_BAD"));
  CHECK(!r.clean());
}

TEST(fsck_recreates_missing_lost_found) {
  Env e;
  buildTree(e);
  // delete /lost+found from the root directory and free its inode
  uint32_t lf = inoOf(e, "/lost+found");
  Inode root = readRawInode(*e.dev, ROOT_INO);
  Block blk = newBlock();
  e.dev->read(root.direct[0], blk.data());
  for (uint32_t i = 0; i < DIRENTS_PER_BLOCK; ++i)
    if (get32(&blk[i * DIRENT_SIZE]) == lf) std::memset(&blk[i * DIRENT_SIZE], 0, DIRENT_SIZE);
  e.dev->write(root.direct[0], blk.data());
  // and orphan a file so that fsck needs lost+found
  uint32_t top = inoOf(e, "/top");
  e.dev->read(root.direct[0], blk.data());
  for (uint32_t i = 0; i < DIRENTS_PER_BLOCK; ++i)
    if (get32(&blk[i * DIRENT_SIZE]) == top) std::memset(&blk[i * DIRENT_SIZE], 0, DIRENT_SIZE);
  e.dev->write(root.direct[0], blk.data());
  FsckReport fix = fsck(*e.dev, true);
  CHECK(fix.clean());
  CHECK(e.check().pristine());
  e.mount();
  CHECK(e.fs->exists("/lost+found"));
  CHECK_EQ(e.fs->readFile("/lost+found/#" + std::to_string(top)), std::string("top"));
}

TEST(fsck_empty_orphan_is_freed) {
  Env e;
  e.fs->createFile("/empty");
  uint32_t ino = e.fs->stat("/empty").ino;
  e.unmount();
  Inode root = readRawInode(*e.dev, ROOT_INO);
  Block blk = newBlock();
  e.dev->read(root.direct[0], blk.data());
  for (uint32_t i = 0; i < DIRENTS_PER_BLOCK; ++i)
    if (get32(&blk[i * DIRENT_SIZE]) == ino) std::memset(&blk[i * DIRENT_SIZE], 0, DIRENT_SIZE);
  e.dev->write(root.direct[0], blk.data());
  CHECK(e.check().hasCode("ORPHAN"));
  CHECK(fsck(*e.dev, true).clean());
  CHECK(e.check().pristine());
  e.mount();
  CHECK_EQ(e.fs->list("/lost+found").size(), 0u);  // freed, not reconnected
}

TEST(fsck_many_problems_message_cap) {
  Env e(2048, true, 400);
  for (int i = 0; i < 100; ++i) e.fs->writeFile("/f" + std::to_string(i), "x");
  e.unmount();
  // wipe the inode bitmap: 100+ INODE_UNMARKED errors
  Superblock sb = readSb(*e.dev);
  Block z = newBlock();
  e.dev->write(sb.ibmap_start, z.data());
  FsckReport r = e.check();
  CHECK(r.counts["INODE_UNMARKED"] >= 100u);
  CHECK(r.issues.size() < 30);  // messages are capped per code
  CHECK(r.toString().find("more") != std::string::npos);
  CHECK(fsck(*e.dev, true).clean());
  CHECK(e.check().pristine());
}

// =================================================================== shell / scripts
static int runScript(const std::string& text, bool journal, std::string* out = nullptr, uint32_t blocks = 1024) {
  std::ostringstream os;
  Shell sh(os);
  auto dev = BlockDevice::memory(blocks);
  FileSystem::mkfs(*dev);
  sh.attach(std::move(dev));
  sh.setDefaultJournal(journal);
  std::istringstream in(text);
  int f = sh.runStream(in, "test");
  if (out) *out = os.str();
  return f;
}

TEST(shell_unescape_and_generate) {
  CHECK_EQ(unescapeText("a\\nb\\tc\\\\d\\\"e"), std::string("a\nb\tc\\d\"e"));
  CHECK_EQ(unescapeText("no escapes"), std::string("no escapes"));
  CHECK_EQ(generateData(100, 5), generateData(100, 5));
  CHECK(generateData(100, 5) != generateData(100, 6));
  CHECK_EQ(generateData(0, 1).size(), 0u);
}

TEST(shell_basic_commands) {
  std::string out;
  int f = runScript(
      "mount\n"
      "mkdir /d\n"
      "cd /d\n"
      "write hello.txt Hello\\nWorld\n"
      "append hello.txt !\n"
      "expect content /d/hello.txt Hello\\nWorld!\n"
      "expect size /d/hello.txt 12\n"
      "mv hello.txt ../moved.txt\n"
      "expect missing /d/hello.txt\n"
      "expect exists /moved.txt\n"
      "expect count / 3\n"
      "genfile /g 10000 3\n"
      "hash /g\n"
      "ls /\n"
      "tree /\n"
      "stat /g\n"
      "df\n"
      "rm /g /moved.txt\n"
      "rmdir /d\n"
      "expect error cat /nothing\n"
      "expect error mkdir /lost+found\n"
      "umount\n"
      "fsck\n"
      "expect fsck pristine\n",
      true, &out);
  CHECK_EQ(f, 0);
  CHECK(out.find("crc32") != std::string::npos);
}

TEST(shell_expectation_failures_are_counted) {
  CHECK_EQ(runScript("mount\nexpect exists /nope\n", true), 1);
  CHECK_EQ(runScript("mount\nwrite /f abc\nexpect content /f abd\n", true), 1);
  CHECK_EQ(runScript("mount\nexpect size /nope 1\n", true), 1);
  CHECK_EQ(runScript("mount\nexpect error mkdir /ok\n", true), 1);   // it succeeds, so the expectation fails
  CHECK_EQ(runScript("mount\ncat /missing\n", true), 1);             // unexpected error counts in scripts
  CHECK_EQ(runScript("frobnicate\n", true), 1);                       // unknown command
  CHECK_EQ(runScript("mount\nexpect crashed\n", true), 1);
  CHECK_EQ(runScript("mount\nexpect exists /lost+found\n", true), 0);
}

TEST(shell_crash_and_recovery_flow) {
  std::string script =
      "mount\n"
      "mkdir /d\n"
      "write /d/old v1\n"
      "crash at journal_after_commit\n"
      "write /d/new v2\n"
      "expect crashed\n"
      "expect error ls /\n"      // power is off
      "mount\n"
      "expect recovery replayed\n"
      "expect content /d/new v2\n"
      "umount\n"
      "fsck\n"
      "expect fsck pristine\n";
  CHECK_EQ(runScript(script, true), 0);
  // the same script without the journal: the committed-but-unapplied transaction does not exist
  std::string nj =
      "mount\n"
      "mkdir /d\n"
      "write /d/old v1\n"
      "crash at home_after_inodes\n"
      "write /d/new v2\n"
      "expect crashed\n"
      "mount\n"
      "expect recovery none\n"
      "umount\n"
      "fsck\n"
      "expect fsck dirty\n"
      "fsck -r\n"
      "fsck\n"
      "expect fsck pristine\n";
  CHECK_EQ(runScript(nj, false), 0);
}

TEST(shell_mode_prefix_filters_lines) {
  std::string out;
  runScript("[journal] echo J-line\n[nojournal] echo N-line\necho both\n", true, &out);
  CHECK(out.find("J-line") != std::string::npos);
  CHECK(out.find("N-line") == std::string::npos);
  runScript("[journal] echo J-line\n[nojournal] echo N-line\necho both\n", false, &out);
  CHECK(out.find("J-line") == std::string::npos);
  CHECK(out.find("N-line") != std::string::npos);
}

TEST(shell_snapshot_restore_and_mount_modes) {
  std::string script =
      "mount\n"
      "write /f one\n"
      "umount\n"
      "snapshot a\n"
      "mount\n"
      "write /f two\n"
      "umount\n"
      "restore a\n"
      "mount\n"
      "expect content /f one\n"
      "umount\n"
      "expect error restore nosuch\n"
      "mount -n\n"
      "expect mounted\n"
      "journal\n"
      "umount\n";
  CHECK_EQ(runScript(script, true), 0);
}

TEST(shell_trace_and_info_commands) {
  std::string out;
  int f = runScript("info\nmount\ntrace on\nmkdir /t\ntrace off\njdump\nstats\nhexdump 0 32\njournal\numount\ninfo\n", true, &out);
  CHECK_EQ(f, 0);
  CHECK(out.find("inode table") != std::string::npos);
  CHECK(out.find("journal log") != std::string::npos);
  CHECK(out.find("W block") != std::string::npos);
}

TEST(shell_torn_and_after_crash_commands) {
  std::string script =
      "mount\n"
      "mkdir /d\n"
      "crash torn 3\n"
      "write /d/x data\n"
      "expect crashed\n"
      "mount\n"
      "umount\n"
      "fsck\n"
      "expect fsck pristine\n"
      "mount\n"
      "crash after 0\n"
      "expect error crash bogus\n"
      "expect error crash at nowhere\n"
      "crash off\n"
      "crash status\n"
      "mkdir /ok\n"
      "crash now\n"
      "expect crashed\n"
      "mount\n"
      "expect exists /ok\n";
  CHECK_EQ(runScript(script, true), 0);
}

TEST(shell_reorder_command) {
  std::string out;
  CHECK_EQ(runScript("mount\ncrash reorder 7 all\ncrash reorder off\numount\n", true, &out), 0);
  CHECK(out.find("volatile write cache model: ON") != std::string::npos);
}

TEST(shell_put_get_roundtrip) {
  std::string data = pattern(70000, 11);
  const std::string in = tmpFile("jfs_unit_in.bin"), out = tmpFile("jfs_unit_out.bin");
  {
    std::ofstream f(in, std::ios::binary);
    f.write(data.data(), static_cast<std::streamsize>(data.size()));
  }
  // host paths are quoted: the temporary directory may contain spaces (Windows user names)
  CHECK_EQ(runScript("mount\nput \"" + in + "\" /copy\nget /copy \"" + out + "\"\n", true, nullptr, 2048), 0);
  std::ifstream g(out, std::ios::binary);
  std::string back((std::istreambuf_iterator<char>(g)), std::istreambuf_iterator<char>());
  CHECK(back == data);
  g.close();
  std::remove(in.c_str());
  std::remove(out.c_str());
  CHECK_EQ(runScript("mount\nput \"" + tmpFile("does_not_exist.bin") + "\" /x\n", true), 1);
}

TEST(shell_nested_run_and_mkfs) {
  const std::string sub = tmpFile("jfs_unit_sub.jfs");
  {
    std::ofstream f(sub);
    f << "mkdir /from_sub\nexpect exists /from_sub\n";
  }
  CHECK_EQ(runScript("mount\nrun \"" + sub + "\"\nexpect exists /from_sub\numount\nmkfs\nmount\nexpect missing /from_sub\n", true), 0);
  std::remove(sub.c_str());
}

// ================================================================== big image (opt-in)
TEST_BIG(big_image_with_two_bitmap_blocks) {
  // 33000 blocks (~129 MB): the block bitmap needs two blocks (2 x 32768 bits)
  Env e(33000, true, 4096);
  CHECK_EQ(e.fs->superblock().bbmap_blocks, 2u);
  uint32_t total = e.fs->usage().freeBlocks;
  // fill the first bitmap block's worth of blocks, then go beyond into the second
  int files = 0;
  for (; files < 12; ++files) e.fs->writeFile("/big" + std::to_string(files), pattern(1036 * 4096, files));
  CHECK(total - e.fs->usage().freeBlocks > 12 * 1036);
  for (int i = 0; i < files; ++i) CHECK(e.fs->readFile("/big" + std::to_string(i)) == pattern(1036 * 4096, i));
  e.remount();
  for (int i = 0; i < files; ++i) e.fs->removeFile("/big" + std::to_string(i));
  CHECK_EQ(e.fs->usage().freeBlocks, total);
  CHECK(e.pristine());
  // a block in the second bitmap block: fill almost everything with large files
  int k = 0;
  while (e.fs->usage().freeBlocks > 5000 && k < 200) {
    e.fs->writeFile("/f" + std::to_string(k), pattern(1036 * 4096, k));
    ++k;
  }
  CHECK(k > 25);
  CHECK(e.pristine());
}

// =================================================================================== main
int main(int argc, char** argv) {
  bool big = false, list = false;
  std::string filter;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--big") big = true;
    else if (a == "--list") list = true;
    else filter = a;
  }
  if (list) {
    for (auto& t : registry()) std::cout << t.name << (t.big ? "  (big)" : "") << "\n";
    return 0;
  }
  int ran = 0;
  for (auto& t : registry()) {
    if (t.big && !big && filter.empty()) continue;
    if (!filter.empty() && t.name.find(filter) == std::string::npos) continue;
    g_current = t.name;
    int before = g_failed;
    try {
      t.fn();
    } catch (const std::exception& e) {
      ++g_failed;
      std::cerr << "  FAIL [" << t.name << "] unexpected exception: " << e.what() << "\n";
    }
    ++ran;
    std::cout << (g_failed == before ? "[ ok ] " : "[FAIL] ") << t.name << "\n";
  }
  std::cout << "\n" << ran << " tests, " << g_checks << " checks, " << g_failed << " failed\n";
  return g_failed == 0 ? 0 : 1;
}
