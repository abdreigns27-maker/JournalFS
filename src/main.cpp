// journalfs - command line front end.
//
//   journalfs mkfs <image> [--blocks N | --size-mb N] [--inodes N] [--journal-blocks N]
//   journalfs shell <image> [--no-journal] [--no-barriers]
//   journalfs run <script> [--image FILE | --blocks N] [--mode journal|nojournal|both] [--quiet]
//   journalfs fsck <image> [-r]
//   journalfs info <image>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "device.h"
#include "fs.h"
#include "fsck.h"
#include "shell.h"

using namespace jfs;

static void usage() {
  std::cout <<
      "JournalFS - a crash-consistent journaling file system on a disk-image file\n"
      "\n"
      "usage:\n"
      "  journalfs mkfs  <image> [--blocks N | --size-mb N] [--inodes N] [--journal-blocks N]\n"
      "  journalfs shell <image> [--no-journal] [--no-barriers]\n"
      "  journalfs run   <script.jfs> [--image FILE | --blocks N] [--mode journal|nojournal|both] [--quiet]\n"
      "  journalfs fsck  <image> [-r]\n"
      "  journalfs info  <image>\n"
      "\n"
      "mkfs defaults: 4096 blocks of 4 KB (16 MB), 64-block journal.\n"
      "run  : executes a crash-test / demo script on a fresh in-memory disk (default 2048 blocks)\n"
      "       or on the given image; --mode both runs it once with and once without the journal.\n"
      "shell: interactive session ('help' lists the commands, 'crash ...' injects power failures).\n";
}

static bool parseNum(const std::string& s, uint32_t& v) {
  try {
    size_t used = 0;
    unsigned long long x = std::stoull(s, &used, 0);
    if (used != s.size() || x > 0xFFFFFFFFULL) return false;
    v = static_cast<uint32_t>(x);
    return true;
  } catch (...) {
    return false;
  }
}

static int cmdMkfs(const std::vector<std::string>& a) {
  if (a.empty()) {
    usage();
    return 2;
  }
  std::string image = a[0];
  uint32_t blocks = 4096, inodes = 0, jblocks = DEFAULT_JOURNAL_BLOCKS;
  for (size_t i = 1; i < a.size(); ++i) {
    uint32_t v;
    if (i + 1 >= a.size() || !parseNum(a[i + 1], v)) {
      std::cerr << "mkfs: option " << a[i] << " needs a number\n";
      return 2;
    }
    if (a[i] == "--blocks") blocks = v;
    else if (a[i] == "--size-mb") {
      if (v == 0 || v > 16000) {
        std::cerr << "mkfs: --size-mb must be between 1 and 16000\n";
        return 2;
      }
      blocks = v * 256;
    }
    else if (a[i] == "--inodes") inodes = v;
    else if (a[i] == "--journal-blocks") jblocks = v;
    else {
      std::cerr << "mkfs: unknown option " << a[i] << "\n";
      return 2;
    }
    ++i;
  }
  auto dev = BlockDevice::createImage(image, blocks);
  FileSystem::mkfs(*dev, inodes, jblocks);
  Block b = newBlock();
  dev->read(0, b.data());
  Superblock sb;
  sb.decode(b);
  std::cout << "created " << image << ": " << blocks << " blocks (" << (static_cast<uint64_t>(blocks) * BLOCK_SIZE) / 1024
            << " KB), " << sb.ninodes << " inodes, journal " << sb.journal_blocks << " blocks, data region " << sb.dataBlocks()
            << " blocks\n";
  return 0;
}

static int cmdShell(const std::vector<std::string>& a) {
  if (a.empty()) {
    usage();
    return 2;
  }
  bool journal = true, barriers = true;
  for (size_t i = 1; i < a.size(); ++i) {
    if (a[i] == "--no-journal") journal = false;
    else if (a[i] == "--no-barriers") barriers = false;
    else {
      std::cerr << "shell: unknown option " << a[i] << "\n";
      return 2;
    }
  }
  Shell sh(std::cout);
  sh.attach(BlockDevice::openImage(a[0]));
  sh.setDefaultJournal(journal);
  std::cout << "JournalFS shell - type 'help' for commands, 'exit' to leave, 'poweroff' to leave without unmounting.\n";
  sh.execute(std::string("mount") + (barriers ? "" : " --no-barriers"));
  std::string line;
  while (true) {
    std::cout << sh.prompt() << std::flush;
    if (!std::getline(std::cin, line)) break;
    if (!sh.execute(line)) return 0;
  }
  std::cout << "\n";
  sh.shutdown();
  return 0;
}

static int cmdRun(const std::vector<std::string>& a) {
  if (a.empty()) {
    usage();
    return 2;
  }
  std::string script = a[0], image, mode = "journal";
  uint32_t blocks = 2048;
  bool quiet = false;
  for (size_t i = 1; i < a.size(); ++i) {
    if (a[i] == "--quiet") {
      quiet = true;
    } else if (a[i] == "--image" && i + 1 < a.size()) {
      image = a[++i];
    } else if (a[i] == "--blocks" && i + 1 < a.size()) {
      if (!parseNum(a[++i], blocks)) {
        std::cerr << "run: bad block count\n";
        return 2;
      }
    } else if (a[i] == "--mode" && i + 1 < a.size()) {
      mode = a[++i];
    } else {
      std::cerr << "run: unknown option " << a[i] << "\n";
      return 2;
    }
  }
  std::vector<bool> modes;
  if (mode == "journal") modes = {true};
  else if (mode == "nojournal") modes = {false};
  else if (mode == "both") modes = {true, false};
  else {
    std::cerr << "run: --mode must be journal, nojournal or both\n";
    return 2;
  }
  int failures = 0;
  for (bool j : modes) {
    if (modes.size() > 1) std::cout << "\n======== mode: journal " << (j ? "ON" : "OFF") << " ========\n";
    Shell sh(std::cout);
    if (image.empty()) {
      auto dev = BlockDevice::memory(blocks);
      FileSystem::mkfs(*dev);
      sh.attach(std::move(dev));
    } else {
      sh.attach(BlockDevice::openImage(image));
    }
    sh.setDefaultJournal(j);
    sh.setEchoCommands(!quiet);
    int f = sh.runFile(script);
    sh.shutdown();
    failures += f;
    if (f == 0)
      std::cout << "RESULT: all " << sh.expectationsRun() << " expectations met\n";
    else
      std::cout << "RESULT: " << f << " failure(s) (" << sh.expectationsRun() << " expectations checked)\n";
  }
  return failures == 0 ? 0 : 1;
}

static int cmdFsck(const std::vector<std::string>& a) {
  if (a.empty()) {
    usage();
    return 2;
  }
  bool repair = a.size() > 1 && (a[1] == "-r" || a[1] == "--repair");
  auto dev = BlockDevice::openImage(a[0]);
  FsckReport r = fsck(*dev, repair);
  std::cout << r.toString();
  return r.clean() ? 0 : 1;
}

static int cmdInfo(const std::vector<std::string>& a) {
  if (a.empty()) {
    usage();
    return 2;
  }
  Shell sh(std::cout);
  sh.attach(BlockDevice::openImage(a[0]));
  sh.execute("info");
  sh.execute("jdump");
  return 0;
}

int main(int argc, char** argv) {
  if (argc < 2) {
    usage();
    return 2;
  }
  std::string cmd = argv[1];
  std::vector<std::string> rest(argv + 2, argv + argc);
  try {
    if (cmd == "mkfs") return cmdMkfs(rest);
    if (cmd == "shell") return cmdShell(rest);
    if (cmd == "run") return cmdRun(rest);
    if (cmd == "fsck") return cmdFsck(rest);
    if (cmd == "info") return cmdInfo(rest);
    if (cmd == "help" || cmd == "--help" || cmd == "-h") {
      usage();
      return 0;
    }
  } catch (const std::exception& e) {
    std::cerr << "journalfs: " << e.what() << "\n";
    return 1;
  }
  usage();
  return 2;
}
