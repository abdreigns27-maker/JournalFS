// JournalFS - the file system itself.
//
// Layers (each uses only the one below):
//   Shell  ->  FileSystem (paths, inodes, directories, file data)
//          ->  journal (transactions, commit, checkpoint, replay)  [journal.cpp]
//          ->  BlockDevice (the only code that touches the disk image)
//
// Every operation builds one transaction: the set of *metadata* blocks it changes
// (inode table, bitmaps, directory blocks, indirect blocks). File data is written
// straight to its final blocks first (ordered mode), and the transaction is committed
// afterwards, either through the single write-ahead journal or - in "no journal" mode -
// directly to the home locations (so the benefit of the journal can be measured).
#pragma once

#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "device.h"
#include "journal.h"
#include "layout.h"

namespace jfs {

// A normal file-system error (no such file, no space, ...). Not a crash.
struct FsError : std::runtime_error {
  using std::runtime_error::runtime_error;
};

struct MountOptions {
  bool journal = true;   // use the write-ahead journal and replay it after a crash
  bool barriers = true;  // issue write barriers where the protocol needs them
};

struct MountInfo {
  bool wasDirty = false;        // previous shutdown was not clean
  bool journalEnabled = true;
  bool replayed = false;        // a committed transaction was replayed
  bool discarded = false;       // an uncommitted (incomplete) transaction was thrown away
  uint64_t seq = 0;             // sequence number of the replayed/discarded transaction
  uint32_t blocksReplayed = 0;
  uint64_t blockWrites = 0;     // device writes done by mount
  double millis = 0;
  std::string note;
};

struct StatInfo {
  uint32_t ino = 0;
  uint16_t type = T_FREE;
  uint16_t links = 0;
  uint32_t size = 0;
  uint32_t mtime = 0;
  uint32_t blocks = 0;  // data blocks (plus the indirect block, if any)
};

struct DirEntryInfo {
  std::string name;
  uint32_t ino = 0;
  uint16_t type = T_FREE;
  uint32_t size = 0;
};

struct FsUsage {
  uint32_t totalBlocks = 0, dataBlocks = 0, freeBlocks = 0;
  uint32_t totalInodes = 0, freeInodes = 0;
};

struct FsStats {
  uint64_t txns = 0;            // transactions committed
  uint64_t txnBlocks = 0;       // metadata blocks inside those transactions
  uint64_t journalWrites = 0;   // device writes into the journal (desc + data + commit + jsb)
  uint64_t homeWrites = 0;      // metadata writes to final locations
  uint64_t dataWrites = 0;      // file data writes
};

uint32_t nowTimestamp();

class FileSystem {
 public:
  explicit FileSystem(BlockDevice& dev) : dev_(dev) {}
  FileSystem(const FileSystem&) = delete;
  FileSystem& operator=(const FileSystem&) = delete;

  // Formats the device. ninodes == 0 picks a default; creates /lost+found.
  static void mkfs(BlockDevice& dev, uint32_t ninodes = 0,
                   uint32_t journalBlocks = DEFAULT_JOURNAL_BLOCKS);

  MountInfo mount(const MountOptions& opts = MountOptions());
  void unmount();
  bool mounted() const { return mounted_; }
  bool journalEnabled() const { return journal_; }

  // ---- operations (absolute paths only; "." and ".." are resolved by the shell) ----
  void mkdir(const std::string& path);
  void rmdir(const std::string& path);
  void createFile(const std::string& path);                 // fails if it exists
  void writeFile(const std::string& path, const std::string& data);   // create or replace
  void appendFile(const std::string& path, const std::string& data);  // create or append
  std::string readFile(const std::string& path);
  void removeFile(const std::string& path);
  void rename(const std::string& from, const std::string& to);
  StatInfo stat(const std::string& path);
  std::vector<DirEntryInfo> list(const std::string& path);
  bool exists(const std::string& path);

  // ---- information ----
  FsUsage usage();
  std::string dumpTree();  // canonical description of the whole tree (names, sizes, CRCs)
  std::string journalStatus();
  const Superblock& superblock() const { return sb_; }
  uint64_t lastCheckpointedSeq() const { return jsb_.last_ckpt_seq; }
  uint32_t maxTxnBlocks() const {
    uint32_t m = jsb_.log_blocks >= 2 ? jsb_.log_blocks - 2 : 0;
    return m < DESC_MAX_TARGETS ? m : DESC_MAX_TARGETS;
  }
  const FsStats& stats() const { return stats_; }
  void resetStats() { stats_ = FsStats(); }

 private:
  // ---- transaction buffer: block images modified by the operation in progress ----
  struct TxnGuard {
    explicit TxnGuard(FileSystem& f) : fs(f) { fs.txn_.clear(); }
    ~TxnGuard() { fs.txn_.clear(); }
    FileSystem& fs;
  };
  Block viewBlk(uint32_t b);           // current version (transaction copy if present)
  const Block& viewRef(uint32_t b, Block& tmp);
  Block& mod(uint32_t b);              // make b part of the transaction, return it for editing
  void putBlk(uint32_t b, const Block& blk);
  void commitTxn();
  void barrier() { if (barriers_) dev_.flush(); }

  // ---- journal (journal.cpp) ----
  void journalCommit();
  void directCommit();
  void homeWrite(const std::vector<std::pair<uint32_t, const Block*>>& blocks);
  int regionOf(uint32_t b) const;
  uint32_t logBlock(uint32_t i) const { return sb_.journal_start + 1 + i; }
  void recover(MountInfo& info);
  void abandonJournal(MountInfo& info);
  void writeJsb();

  // ---- inodes, bitmaps ----
  Inode readInode(uint32_t ino);
  void writeInode(uint32_t ino, const Inode& in);
  uint32_t allocInode();
  void freeInode(uint32_t ino);
  std::vector<uint32_t> allocDataBlocks(uint32_t n);
  void freeDataBlock(uint32_t blk);
  void checkData(uint32_t blk) const;

  // ---- file block map ----
  std::vector<uint32_t> fileBlocks(const Inode& in);  // data blocks, in order
  void freeFileBlocks(Inode& in);                     // frees data + indirect, zeros pointers

  // ---- directories ----
  uint32_t dirFind(const Inode& dir, const std::string& name);
  void dirAdd(uint32_t dirIno, const std::string& name, uint32_t child);
  void dirRemove(uint32_t dirIno, const std::string& name);
  bool dirEmpty(const Inode& dir);
  std::vector<std::pair<std::string, uint32_t>> dirEntries(const Inode& dir);
  std::vector<uint32_t> dirBlocks(const Inode& dir);

  // ---- paths ----
  static std::vector<std::string> splitPath(const std::string& path);
  uint32_t lookup(const std::vector<std::string>& comps, size_t count);
  uint32_t resolve(const std::string& path);
  void resolveParent(const std::string& path, uint32_t& parent, std::string& name);

  // ---- internals shared by public operations ----
  void writeFileLocked(const std::string& path, const std::string& data, bool mustCreate);
  void dumpDir(uint32_t ino, const std::string& path, std::string& out);
  void requireMounted() const;

  BlockDevice& dev_;
  Superblock sb_;
  JournalSB jsb_;
  bool mounted_ = false;
  bool journal_ = true;
  bool barriers_ = true;
  std::mutex mu_;   // the one global lock: one operation (and one transaction) at a time
  std::map<uint32_t, Block> txn_;
  FsStats stats_;
};

}  // namespace jfs
