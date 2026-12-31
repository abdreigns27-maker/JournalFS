// JournalFS - fsck implementation. See fsck.h for the list of error codes.
//
// Passes
//   0  superblock, journal superblock, pending journal transaction, dirty flag
//   1  every inode: type, size, block pointers; builds the map "block -> owner"
//   2  walk the directory tree from the root: entries, names, references
//   3  inodes that nothing refers to (orphans)
//   4  link counts
//   5  inode bitmap and block bitmap against what passes 1-3 found
// In repair mode each pass also fixes what it finds; the image is then checked again.
#include "fsck.h"

#include <algorithm>
#include <cstring>
#include <set>
#include <sstream>

#include "journal.h"

namespace jfs {

// ------------------------------------------------------------------- the report
uint32_t FsckReport::errorCount() const {
  uint32_t n = 0;
  for (const auto& kv : counts)
    if (!isWarningCode(kv.first)) n += kv.second;
  return n;
}

uint32_t FsckReport::warningCount() const {
  uint32_t n = 0;
  for (const auto& kv : counts)
    if (isWarningCode(kv.first)) n += kv.second;
  return n;
}

uint32_t FsckReport::remainingErrors() const {
  if (!repaired) return errorCount();
  uint32_t n = 0;
  for (const auto& kv : afterCounts)
    if (!isWarningCode(kv.first)) n += kv.second;
  return n;
}

bool FsckReport::hasCode(const std::string& code) const {
  auto it = counts.find(code);
  return it != counts.end() && it->second > 0;
}

std::string FsckReport::toString() const {
  std::ostringstream os;
  for (const auto& i : issues) {
    os << (i.warning ? "WARNING " : "ERROR   ") << "[" << i.code << "] " << i.message;
    if (i.fixed) os << "  -> fixed";
    os << "\n";
  }
  for (const auto& kv : counts) {
    uint32_t shown = 0;
    for (const auto& i : issues)
      if (i.code == kv.first) ++shown;
    if (kv.second > shown) os << "         ... and " << (kv.second - shown) << " more [" << kv.first << "]\n";
  }
  if (fatal) {
    os << "fsck: the image cannot be checked (fatal error above)\n";
    return os.str();
  }
  os << "fsck: " << files << " files, " << dirs << " directories, " << inodesUsed << "/" << totalInodes
     << " inodes and " << blocksUsed << "/" << dataBlocks << " data blocks in use\n";
  uint32_t errs = errorCount(), warns = warningCount();
  if (!repaired) {
    if (errs == 0 && warns == 0) os << "fsck: file system is CLEAN\n";
    else if (errs == 0) os << "fsck: file system is consistent (" << warns << " warning(s))\n";
    else os << "fsck: file system is INCONSISTENT: " << errs << " error(s), " << warns << " warning(s)\n";
  } else {
    uint32_t fixed = 0;
    for (const auto& kv : fixedCounts) fixed += kv.second;
    os << "fsck: repair finished: " << errs << " error(s) found, " << fixed << " problem(s) fixed\n";
    uint32_t left = remainingErrors();
    if (left == 0) os << "fsck: re-check: file system is CLEAN\n";
    else os << "fsck: re-check still finds " << left << " error(s)\n";
  }
  return os.str();
}

// ---------------------------------------------------------------------- checker
namespace {

class Checker {
 public:
  Checker(BlockDevice& dev, bool repair) : dev_(dev), repair_(repair) {}
  FsckReport run();

 private:
  static constexpr size_t kMaxShown = 5;

  void issue(const std::string& code, const std::string& msg, bool fixed = false) {
    uint32_t c = ++rep_.counts[code];
    if (fixed) rep_.fixedCounts[code]++;
    if (c <= kMaxShown) {
      FsckIssue i;
      i.warning = FsckReport::isWarningCode(code);
      i.code = code;
      i.message = msg;
      i.fixed = fixed;
      rep_.issues.push_back(i);
    }
  }

  Block getBlock(uint32_t b) {
    auto it = cache_.find(b);
    if (it != cache_.end()) return it->second;
    Block x = newBlock();
    dev_.read(b, x.data());
    return x;
  }
  Block& editBlock(uint32_t b) {
    auto it = cache_.find(b);
    if (it == cache_.end()) it = cache_.emplace(b, getBlock(b)).first;
    return it->second;
  }
  bool validData(uint32_t b) const { return b >= sb_.data_start && b < sb_.total_blocks; }
  void markDirty(uint32_t ino) { dirtyInodes_.insert(ino); }
  static const char* typeName(uint16_t t) { return t == T_DIR ? "directory" : t == T_FILE ? "file" : "free"; }
  std::string describe(uint32_t ino) const {
    std::ostringstream os;
    os << "inode " << ino << " (" << typeName(inodes_[ino].type) << ", " << inodes_[ino].size << " bytes)";
    return os.str();
  }

  bool pass0();
  void loadInodes();
  void checkInode(uint32_t ino);
  void traverse(uint32_t start);
  void orphans();
  void linkCounts();
  void bitmaps();
  void finishRepair();
  uint32_t ensureLostFound();
  bool addEntry(uint32_t dirIno, const std::string& name, uint32_t child);
  static std::string entryName(const uint8_t* e, bool& ok);

  BlockDevice& dev_;
  const bool repair_;
  FsckReport rep_;
  Superblock sb_;
  JournalSB jsb_;
  bool jsbOk_ = false;
  std::vector<Inode> inodes_;
  std::set<uint32_t> dirtyInodes_;
  std::map<uint32_t, Block> cache_;           // modified blocks (repair mode)
  std::map<uint32_t, uint32_t> claim_;        // block -> first owner
  std::set<uint32_t> newBlocks_;              // blocks repair itself allocated (not reported)
  std::map<uint32_t, std::vector<uint32_t>> dirBlocks_;
  std::map<uint32_t, std::string> dirPath_;
  std::vector<uint32_t> refs_;
  std::vector<char> reach_;
  uint32_t lostFound_ = 0;
  bool pendingNeedsAbandon_ = false;
  uint64_t pendingSeq_ = 0;
  bool jsbDirty_ = false;
};

std::string Checker::entryName(const uint8_t* e, bool& ok) {
  size_t len = 0;
  while (len < DIRENT_SIZE - 4 && e[4 + len] != 0) ++len;
  ok = len > 0 && len < DIRENT_SIZE - 4;
  std::string name(reinterpret_cast<const char*>(e + 4), len);
  if (name.find('/') != std::string::npos) ok = false;
  for (unsigned char ch : name)
    if (ch < 0x20 || ch == 0x7f) ok = false;
  return name;
}

// --------------------------------------------------------------------- pass 0
bool Checker::pass0() {
  Block b = getBlock(0);
  std::string why;
  if (!sb_.decode(b)) {
    issue("SB_BAD", "block 0 is not a JournalFS superblock (bad magic, version or block size)");
    return false;
  }
  if (!sb_.geometryOk(dev_.numBlocks(), &why)) {
    issue("SB_BAD", "superblock is inconsistent: " + why);
    return false;
  }
  if (sb_.state != STATE_CLEAN) issue("DIRTY_FLAG", "the file system was not cleanly unmounted");

  Block jb = getBlock(sb_.journal_start);
  jsbOk_ = jsb_.decode(jb) && jsb_.log_blocks + 1 <= sb_.journal_blocks && jsb_.log_blocks >= 3;
  if (!jsbOk_) {
    if (repair_) {
      jsb_ = JournalSB();
      jsb_.log_blocks = sb_.journal_blocks - 1;
      jsbDirty_ = true;
      jsbOk_ = true;
      issue("JSB_BAD", "journal superblock is damaged: re-initialised an empty journal", true);
    } else {
      issue("JSB_BAD", "journal superblock is damaged");
    }
  } else {
    PendingTxn t = readPendingTxn(dev_, sb_, jsb_);
    if (t.haveDesc) {
      std::ostringstream os;
      if (t.committed)
        os << "committed transaction #" << t.seq << " (" << t.targets.size()
           << " blocks) is waiting in the journal: mounting with the journal replays it";
      else
        os << "an incomplete transaction #" << t.seq << " is in the journal (never committed, will be discarded)";
      if (repair_) {
        pendingNeedsAbandon_ = true;
        pendingSeq_ = t.seq;
        os << " (journal contents abandoned by repair)";
        issue("JOURNAL_PENDING", os.str(), true);
      } else {
        issue("JOURNAL_PENDING", os.str());
      }
    }
  }
  rep_.totalInodes = sb_.ninodes;
  rep_.dataBlocks = sb_.dataBlocks();
  return true;
}

void Checker::loadInodes() {
  inodes_.assign(sb_.ninodes + 1, Inode());
  for (uint32_t bi = 0; bi < sb_.itable_blocks; ++bi) {
    Block b = getBlock(sb_.itable_start + bi);
    for (uint32_t i = 0; i < INODES_PER_BLOCK; ++i) {
      uint64_t ino = static_cast<uint64_t>(bi) * INODES_PER_BLOCK + i;
      if (ino == 0 || ino > sb_.ninodes) continue;
      inodes_[ino].decode(&b[i * INODE_SIZE]);
    }
  }
  refs_.assign(sb_.ninodes + 1, 0);
  reach_.assign(sb_.ninodes + 1, 0);
}

// --------------------------------------------------------------------- pass 1
void Checker::checkInode(uint32_t ino) {
  Inode& in = inodes_[ino];
  if (in.type == T_FREE) return;
  if (in.type > T_DIR) {
    std::ostringstream os;
    os << "inode " << ino << " has invalid type " << in.type;
    if (repair_) {
      in = Inode();
      markDirty(ino);
    }
    issue("INODE_BAD_TYPE", os.str(), repair_);
    return;
  }
  const bool isDir = in.type == T_DIR;
  if (isDir && in.size % BLOCK_SIZE != 0) {
    issue("DIR_SIZE", describe(ino) + ": directory size is not a multiple of the block size", repair_);
    if (repair_) {
      in.size = static_cast<uint32_t>(std::min<uint64_t>(((static_cast<uint64_t>(in.size) + BLOCK_SIZE - 1) / BLOCK_SIZE) * BLOCK_SIZE, 0xFFFFF000ULL));
      markDirty(ino);
    }
  }
  uint32_t nb = in.nblocks();
  const uint32_t maxNb = isDir ? NDIRECT : MAX_FILE_BLOCKS;
  uint32_t k = std::min(nb, maxNb);
  int64_t firstBad = -1;
  auto noteBad = [&](uint32_t idx) {  // remember the earliest damaged block index
    if (firstBad < 0 || static_cast<int64_t>(idx) < firstBad) firstBad = idx;
  };
  if (nb > maxNb) {
    issue("INODE_BAD_PTR", describe(ino) + ": size is larger than the maximum for its type", repair_);
    noteBad(maxNb);
  }

  std::set<uint32_t> seen;          // blocks already accepted for this inode
  std::vector<char> ok(k, 0);
  Block ib;
  bool indOk = false;
  uint32_t indBlk = 0;
  for (uint32_t i = 0; i < k; ++i) {
    uint32_t p;
    if (i < NDIRECT) {
      p = in.direct[i];
    } else {
      if (i == NDIRECT) {
        if (!validData(in.indirect)) {
          issue("INODE_BAD_PTR", describe(ino) + ": indirect block pointer " + std::to_string(in.indirect) + " is out of range", repair_);
          noteBad(i);
          if (repair_) break;
        } else if (claim_.count(in.indirect)) {
          issue("BLOCK_DUP", describe(ino) + ": indirect block " + std::to_string(in.indirect) + " already belongs to inode " + std::to_string(claim_[in.indirect]), repair_);
          noteBad(i);
          if (repair_) break;
        } else {
          indOk = true;
          indBlk = in.indirect;
          ib = getBlock(indBlk);
        }
      }
      if (!indOk) continue;
      p = get32(&ib[4 * (i - NDIRECT)]);
    }
    if (!validData(p)) {
      issue("INODE_BAD_PTR", describe(ino) + ": block pointer #" + std::to_string(i) + " = " + std::to_string(p) + " is out of range", repair_);
      noteBad(i);
      if (repair_) break;
      continue;
    }
    if (claim_.count(p)) {
      issue("BLOCK_DUP", describe(ino) + ": block " + std::to_string(p) + " already belongs to inode " + std::to_string(claim_[p]), repair_);
      noteBad(i);
      if (repair_) break;
      continue;
    }
    // a block that appears twice inside one inode
    if (!seen.insert(p).second) {
      issue("BLOCK_DUP", describe(ino) + ": block " + std::to_string(p) + " is used twice by the same inode", repair_);
      noteBad(i);
      if (repair_) break;
      continue;
    }
    ok[i] = 1;
  }

  if (repair_ && firstBad >= 0) {
    uint32_t keep = static_cast<uint32_t>(firstBad);
    if (keep > k) keep = k;
    uint64_t newSize = std::min<uint64_t>(in.size, static_cast<uint64_t>(keep) * BLOCK_SIZE);
    in.size = static_cast<uint32_t>(newSize);
    for (uint32_t i = keep; i < NDIRECT; ++i) in.direct[i] = 0;
    if (keep <= NDIRECT) {
      in.indirect = 0;
      indOk = false;
    }
    for (uint32_t i = keep; i < k; ++i) ok[i] = 0;
    markDirty(ino);
  }

  // register ownership
  std::vector<uint32_t> list;
  for (uint32_t i = 0; i < k; ++i) {
    if (!ok[i]) continue;
    uint32_t p = i < NDIRECT ? in.direct[i] : get32(&ib[4 * (i - NDIRECT)]);
    claim_[p] = ino;
    list.push_back(p);
  }
  if (indOk && (!repair_ || in.indirect != 0)) claim_[indBlk] = ino;
  if (isDir) dirBlocks_[ino] = list;
}

// --------------------------------------------------------------------- pass 2
void Checker::traverse(uint32_t start) {
  std::vector<uint32_t> stack{start};
  reach_[start] = 1;
  while (!stack.empty()) {
    uint32_t d = stack.back();
    stack.pop_back();
    const std::string dpath = dirPath_.count(d) ? dirPath_[d] : "";
    const std::string shown = dpath.empty() ? "/" : dpath;
    std::set<std::string> names;
    for (uint32_t blk : dirBlocks_[d]) {
      Block b = getBlock(blk);
      bool modified = false;
      for (uint32_t slot = 0; slot < DIRENTS_PER_BLOCK; ++slot) {
        uint8_t* e = &b[slot * DIRENT_SIZE];
        uint32_t child = get32(e);
        if (child == 0) continue;
        bool nameOk;
        std::string name = entryName(e, nameOk);
        auto drop = [&]() {
          std::memset(e, 0, DIRENT_SIZE);
          modified = true;
        };
        if (!nameOk) {
          issue("DIR_BAD_ENTRY", shown + ": entry in slot " + std::to_string(slot) + " has an invalid name", repair_);
          if (repair_) drop();
          continue;
        }
        const std::string full = (dpath.empty() ? "" : dpath) + "/" + name;
        if (child > sb_.ninodes || inodes_[child].type == T_FREE) {
          issue("DIR_DANGLING", "'" + full + "' points to inode " + std::to_string(child) + ", which is " +
                                    (child > sb_.ninodes ? "out of range" : "free"), repair_);
          if (repair_) drop();
          continue;
        }
        if (!names.insert(name).second) {
          issue("DIR_DUP_NAME", shown + ": name '" + name + "' appears twice", repair_);
          if (repair_) drop();
          continue;
        }
        if (inodes_[child].type == T_DIR) {
          if (reach_[child]) {
            issue("DIR_MULTI_LINK", "directory inode " + std::to_string(child) + " is reachable twice ('" + full + "')", repair_);
            if (repair_) drop();
            continue;
          }
          reach_[child] = 1;
          refs_[child]++;
          dirPath_[child] = full;
          stack.push_back(child);
        } else {
          reach_[child] = 1;
          refs_[child]++;
        }
      }
      if (modified && repair_) cache_[blk] = b;
    }
  }
}

// --------------------------------------------------------------------- pass 3
bool Checker::addEntry(uint32_t dirIno, const std::string& name, uint32_t child) {
  Inode& d = inodes_[dirIno];
  auto put = [&](Block& b, uint32_t slot) {
    uint8_t* e = &b[slot * DIRENT_SIZE];
    std::memset(e, 0, DIRENT_SIZE);
    put32(e, child);
    std::memcpy(e + 4, name.data(), std::min<size_t>(name.size(), NAME_MAX_LEN));
  };
  for (uint32_t blk : dirBlocks_[dirIno]) {
    Block b = getBlock(blk);
    for (uint32_t slot = 0; slot < DIRENTS_PER_BLOCK; ++slot) {
      if (get32(&b[slot * DIRENT_SIZE]) == 0) {
        put(b, slot);
        cache_[blk] = b;
        return true;
      }
    }
  }
  if (d.nblocks() >= NDIRECT) return false;
  // grow the directory by one block: take the first block nobody owns
  uint32_t fresh = 0;
  for (uint32_t blk = sb_.data_start; blk < sb_.total_blocks; ++blk) {
    if (!claim_.count(blk)) {
      fresh = blk;
      break;
    }
  }
  if (!fresh) return false;
  Block nb = newBlock();
  put(nb, 0);
  cache_[fresh] = nb;
  claim_[fresh] = dirIno;
  newBlocks_.insert(fresh);
  d.direct[d.nblocks()] = fresh;
  d.size += BLOCK_SIZE;
  dirBlocks_[dirIno].push_back(fresh);
  markDirty(dirIno);
  return true;
}

uint32_t Checker::ensureLostFound() {
  if (lostFound_) return lostFound_;
  // look for an existing /lost+found in the root directory
  for (uint32_t blk : dirBlocks_[ROOT_INO]) {
    Block b = getBlock(blk);
    for (uint32_t slot = 0; slot < DIRENTS_PER_BLOCK; ++slot) {
      const uint8_t* e = &b[slot * DIRENT_SIZE];
      uint32_t ino = get32(e);
      bool ok;
      if (ino != 0 && ino <= sb_.ninodes && entryName(e, ok) == "lost+found" && inodes_[ino].type == T_DIR) {
        lostFound_ = ino;
        return ino;
      }
    }
  }
  // create it
  uint32_t ino = 0;
  for (uint32_t i = 2; i <= sb_.ninodes; ++i) {
    if (inodes_[i].type == T_FREE) {
      ino = i;
      break;
    }
  }
  if (!ino) return 0;
  Inode d;
  d.type = T_DIR;
  d.links = 1;
  inodes_[ino] = d;
  markDirty(ino);
  dirBlocks_[ino] = {};
  if (!addEntry(ROOT_INO, "lost+found", ino)) {
    inodes_[ino] = Inode();
    return 0;
  }
  refs_[ino] = 1;
  reach_[ino] = 1;
  dirPath_[ino] = "/lost+found";
  lostFound_ = ino;
  return ino;
}

void Checker::orphans() {
  for (uint32_t round = 0; round <= sb_.ninodes; ++round) {
    std::vector<uint32_t> unreachable;
    for (uint32_t ino = 1; ino <= sb_.ninodes; ++ino)
      if (inodes_[ino].type != T_FREE && !reach_[ino]) unreachable.push_back(ino);
    if (unreachable.empty()) return;

    // inodes referred to by an unreachable directory are not orphan roots themselves
    std::set<uint32_t> referenced;
    for (uint32_t d : unreachable) {
      if (inodes_[d].type != T_DIR) continue;
      for (uint32_t blk : dirBlocks_[d]) {
        Block b = getBlock(blk);
        for (uint32_t slot = 0; slot < DIRENTS_PER_BLOCK; ++slot) {
          uint32_t c = get32(&b[slot * DIRENT_SIZE]);
          if (c != 0 && c <= sb_.ninodes && c != d) referenced.insert(c);
        }
      }
    }
    std::vector<uint32_t> roots;
    for (uint32_t ino : unreachable)
      if (!referenced.count(ino)) roots.push_back(ino);
    if (roots.empty()) roots.push_back(unreachable.front());  // a cycle of orphan directories

    for (uint32_t c : roots) {
      if (reach_[c]) continue;
      const Inode& in = inodes_[c];
      const bool empty = in.size == 0;
      std::string msg = describe(c) + " is not referenced by any directory";
      if (repair_) {
        if (empty) {
          inodes_[c] = Inode();
          markDirty(c);
          issue("ORPHAN", msg + " (empty): freed", true);
          continue;
        }
        uint32_t lf = ensureLostFound();
        if (!lf) {
          issue("ORPHAN", msg + " (could not reconnect: no /lost+found)", false);
          reach_[c] = 1;  // avoid looping forever
          continue;
        }
        std::string name = "#" + std::to_string(c);
        if (!addEntry(lf, name, c)) {
          issue("ORPHAN", msg + " (could not reconnect: /lost+found is full)", false);
          reach_[c] = 1;
          continue;
        }
        issue("ORPHAN", msg + ": reconnected as /lost+found/" + name, true);
        refs_[c]++;
        reach_[c] = 1;
        if (in.type == T_DIR) {
          dirPath_[c] = "/lost+found/" + name;
          traverse(c);
        }
      } else {
        issue("ORPHAN", msg);
        // what a repair would do: the reconnect adds one reference
        refs_[c]++;
        reach_[c] = 1;
        if (in.type == T_DIR) {
          dirPath_[c] = "(orphan inode " + std::to_string(c) + ")";
          traverse(c);
        }
      }
    }
  }
}

// --------------------------------------------------------------------- pass 4
void Checker::linkCounts() {
  for (uint32_t ino = 1; ino <= sb_.ninodes; ++ino) {
    Inode& in = inodes_[ino];
    if (in.type == T_FREE || !reach_[ino]) continue;
    uint32_t expected = ino == ROOT_INO ? 1 : refs_[ino];
    if (in.links != expected) {
      issue("LINK_COUNT", describe(ino) + ": link count is " + std::to_string(in.links) + " but " + std::to_string(expected) +
                              " director" + (expected == 1 ? "y entry refers" : "y entries refer") + " to it", repair_);
      if (repair_) {
        in.links = static_cast<uint16_t>(expected);
        markDirty(ino);
      }
    }
  }
}

// --------------------------------------------------------------------- pass 5
void Checker::bitmaps() {
  // inode bitmap
  std::vector<Block> ibm(sb_.ibmap_blocks);
  for (uint32_t i = 0; i < sb_.ibmap_blocks; ++i) ibm[i] = getBlock(sb_.ibmap_start + i);
  std::vector<char> ibmChanged(sb_.ibmap_blocks, 0);
  auto ibit = [&](uint32_t ino) { return bitGet(ibm[ino / BITS_PER_BLOCK], ino % BITS_PER_BLOCK); };
  auto iset = [&](uint32_t ino, bool v) {
    bitSet(ibm[ino / BITS_PER_BLOCK], ino % BITS_PER_BLOCK, v);
    ibmChanged[ino / BITS_PER_BLOCK] = 1;
  };
  if (!ibit(0)) {
    issue("INODE_UNMARKED", "reserved inode 0 is not marked in the inode bitmap", repair_);
    if (repair_) iset(0, true);
  }
  for (uint32_t ino = 1; ino <= sb_.ninodes; ++ino) {
    bool used = inodes_[ino].type != T_FREE;
    bool marked = ibit(ino);
    if (used && !marked) {
      issue("INODE_UNMARKED", describe(ino) + " is in use but marked free in the inode bitmap", repair_);
      if (repair_) iset(ino, true);
    } else if (!used && marked) {
      issue("INODE_LEAK", "inode " + std::to_string(ino) + " is marked used in the inode bitmap but is not in use", repair_);
      if (repair_) iset(ino, false);
    }
  }
  if (repair_)
    for (uint32_t i = 0; i < sb_.ibmap_blocks; ++i)
      if (ibmChanged[i]) cache_[sb_.ibmap_start + i] = ibm[i];

  // block bitmap
  std::vector<Block> bbm(sb_.bbmap_blocks);
  for (uint32_t i = 0; i < sb_.bbmap_blocks; ++i) bbm[i] = getBlock(sb_.bbmap_start + i);
  std::vector<char> bbmChanged(sb_.bbmap_blocks, 0);
  const uint32_t nd = sb_.dataBlocks();
  for (uint32_t idx = 0; idx < nd; ++idx) {
    uint32_t blk = sb_.data_start + idx;
    bool used = claim_.count(blk) != 0;
    Block& bm = bbm[idx / BITS_PER_BLOCK];
    bool marked = bitGet(bm, idx % BITS_PER_BLOCK);
    if (used && !marked) {
      if (!newBlocks_.count(blk))
        issue("BLOCK_UNMARKED", "block " + std::to_string(blk) + " belongs to inode " + std::to_string(claim_[blk]) +
                                    " but is marked free in the block bitmap", repair_);
      if (repair_) {
        bitSet(bm, idx % BITS_PER_BLOCK, true);
        bbmChanged[idx / BITS_PER_BLOCK] = 1;
      }
    } else if (!used && marked) {
      issue("BLOCK_LEAK", "block " + std::to_string(blk) + " is marked used in the block bitmap but no inode owns it", repair_);
      if (repair_) {
        bitSet(bm, idx % BITS_PER_BLOCK, false);
        bbmChanged[idx / BITS_PER_BLOCK] = 1;
      }
    }
  }
  if (repair_)
    for (uint32_t i = 0; i < sb_.bbmap_blocks; ++i)
      if (bbmChanged[i]) cache_[sb_.bbmap_start + i] = bbm[i];
}

// --------------------------------------------------------------------- repair
void Checker::finishRepair() {
  // write the corrected inodes into their table blocks
  for (uint32_t ino : dirtyInodes_) {
    Block& tb = editBlock(sb_.itable_start + ino / INODES_PER_BLOCK);
    inodes_[ino].encode(&tb[(ino % INODES_PER_BLOCK) * INODE_SIZE]);
  }
  for (const auto& kv : cache_) dev_.write(kv.first, kv.second.data());
  if (pendingNeedsAbandon_) {
    jsb_.last_ckpt_seq = pendingSeq_;
    jsbDirty_ = true;
  }
  if (jsbDirty_) {
    Block jb = newBlock();
    jsb_.encode(jb);
    dev_.write(sb_.journal_start, jb.data());
  }
  dev_.flush();
  Superblock s = sb_;
  s.state = STATE_CLEAN;
  Block sbb = newBlock();
  s.encode(sbb);
  dev_.write(0, sbb.data());
  dev_.flush();
}

// ------------------------------------------------------------------------ main
FsckReport Checker::run() {
  rep_.repaired = repair_;
  if (!pass0()) {
    rep_.fatal = true;
    return rep_;
  }
  loadInodes();
  if (inodes_[ROOT_INO].type != T_DIR) {
    issue("ROOT_BAD", "inode 1 (the root directory) is " + std::string(typeName(inodes_[ROOT_INO].type)));
    rep_.fatal = true;
    return rep_;
  }
  for (uint32_t ino = 1; ino <= sb_.ninodes; ++ino) checkInode(ino);
  if (inodes_[ROOT_INO].type != T_DIR) {  // pass 1 may have reset it
    issue("ROOT_BAD", "inode 1 (the root directory) was damaged beyond repair");
    rep_.fatal = true;
    return rep_;
  }
  traverse(ROOT_INO);
  orphans();
  linkCounts();
  bitmaps();

  for (uint32_t ino = 1; ino <= sb_.ninodes; ++ino) {
    if (inodes_[ino].type == T_FILE) rep_.files++;
    else if (inodes_[ino].type == T_DIR) rep_.dirs++;
  }
  rep_.inodesUsed = rep_.files + rep_.dirs;
  rep_.blocksUsed = static_cast<uint32_t>(claim_.size());

  if (repair_) {
    finishRepair();
    // check the repaired image from scratch
    Checker again(dev_, false);
    FsckReport after = again.run();
    rep_.afterCounts = after.counts;
    if (after.fatal) rep_.afterCounts["SB_BAD"] += 1;
    // keep the statistics of the repaired image
    rep_.files = after.files;
    rep_.dirs = after.dirs;
    rep_.inodesUsed = after.inodesUsed;
    rep_.blocksUsed = after.blocksUsed;
  }
  return rep_;
}

}  // namespace

FsckReport fsck(BlockDevice& dev, bool repair) {
  Checker c(dev, repair);
  return c.run();
}

}  // namespace jfs
