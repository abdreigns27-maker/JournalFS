// JournalFS - mkfs, mount/unmount, transaction buffer, bitmaps, inodes, paths.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <sstream>

#include "fs.h"

namespace jfs {

uint32_t nowTimestamp() { return static_cast<uint32_t>(std::time(nullptr)); }

void FileSystem::requireMounted() const {
  if (!mounted_) throw FsError("file system is not mounted");
}

// ------------------------------------------------------------ transaction buffer
Block FileSystem::viewBlk(uint32_t b) {
  auto it = txn_.find(b);
  if (it != txn_.end()) return it->second;
  Block x = newBlock();
  dev_.read(b, x.data());
  return x;
}

const Block& FileSystem::viewRef(uint32_t b, Block& tmp) {
  auto it = txn_.find(b);
  if (it != txn_.end()) return it->second;
  tmp.assign(BLOCK_SIZE, 0);
  dev_.read(b, tmp.data());
  return tmp;
}

Block& FileSystem::mod(uint32_t b) {
  auto it = txn_.find(b);
  if (it == txn_.end()) {
    Block x = newBlock();
    dev_.read(b, x.data());
    it = txn_.emplace(b, std::move(x)).first;
  }
  return it->second;
}

void FileSystem::putBlk(uint32_t b, const Block& blk) { txn_[b] = blk; }

void FileSystem::commitTxn() {
  if (txn_.empty()) return;
  stats_.txns++;
  stats_.txnBlocks += txn_.size();
  if (journal_) journalCommit();
  else directCommit();
  txn_.clear();
}

// ------------------------------------------------------------------------ mkfs
void FileSystem::mkfs(BlockDevice& dev, uint32_t ninodes, uint32_t journalBlocks) {
  uint32_t total = dev.numBlocks();
  if (ninodes == 0) ninodes = std::max<uint32_t>(64, total / 4);
  Superblock sb;
  std::string err;
  if (!Superblock::compute(total, ninodes, journalBlocks, sb, err)) throw FsError("mkfs: " + err);

  // Zero every metadata region (superblock, journal, bitmaps, inode table).
  Block zero = newBlock();
  for (uint32_t b = 0; b < sb.data_start; ++b) dev.write(b, zero.data());

  // Inode bitmap: inode 0 is reserved, inode 1 is the root directory.
  Block ibm = newBlock();
  bitSet(ibm, 0, true);
  bitSet(ibm, ROOT_INO, true);
  dev.write(sb.ibmap_start, ibm.data());

  // Root directory inode.
  Block it = newBlock();
  Inode root;
  root.type = T_DIR;
  root.links = 1;
  root.size = 0;
  root.mtime = nowTimestamp();
  root.encode(&it[ROOT_INO * INODE_SIZE]);
  dev.write(sb.itable_start, it.data());

  // Journal superblock.
  JournalSB j;
  j.log_blocks = journalBlocks - 1;
  j.last_ckpt_seq = 0;
  Block jb = newBlock();
  j.encode(jb);
  dev.write(sb.journal_start, jb.data());

  // Superblock last, so a half-formatted image is never recognised.
  Block sbb = newBlock();
  sb.state = STATE_CLEAN;
  sb.encode(sbb);
  dev.write(0, sbb.data());
  dev.flush();

  // Create /lost+found (used by fsck -r to reconnect orphaned inodes).
  FileSystem fs(dev);
  MountOptions o;
  o.journal = false;
  fs.mount(o);
  fs.mkdir("/lost+found");
  fs.unmount();
}

// ----------------------------------------------------------------------- mount
MountInfo FileSystem::mount(const MountOptions& opts) {
  std::lock_guard<std::mutex> g(mu_);
  if (mounted_) throw FsError("already mounted");
  auto t0 = std::chrono::steady_clock::now();
  uint64_t w0 = dev_.writeCount();

  Block b = newBlock();
  dev_.read(0, b.data());
  Superblock sb;
  if (!sb.decode(b)) throw FsError("not a JournalFS image (bad superblock)");
  std::string why;
  if (!sb.geometryOk(dev_.numBlocks(), &why)) throw FsError("corrupt superblock: " + why);
  sb_ = sb;

  Block jb = newBlock();
  dev_.read(sb_.journal_start, jb.data());
  if (!jsb_.decode(jb)) {
    if (opts.journal) throw FsError("corrupt journal superblock");
    jsb_ = JournalSB();
    jsb_.log_blocks = sb_.journal_blocks - 1;
  }
  if (jsb_.log_blocks + 1 > sb_.journal_blocks) throw FsError("corrupt journal superblock (size)");

  MountInfo info;
  info.wasDirty = sb_.state != STATE_CLEAN;
  info.journalEnabled = opts.journal;
  journal_ = opts.journal;
  barriers_ = opts.barriers;
  txn_.clear();

  if (info.wasDirty) {
    if (journal_) recover(info);
    else abandonJournal(info);
  }

  sb_.state = STATE_DIRTY;
  sb_.mount_count++;
  Block sbb = newBlock();
  sb_.encode(sbb);
  dev_.write(0, sbb.data());
  barrier();
  mounted_ = true;

  info.blockWrites = dev_.writeCount() - w0;
  info.millis = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  return info;
}

void FileSystem::unmount() {
  std::lock_guard<std::mutex> g(mu_);
  requireMounted();
  sb_.state = STATE_CLEAN;
  Block sbb = newBlock();
  sb_.encode(sbb);
  dev_.write(0, sbb.data());
  dev_.flush();
  mounted_ = false;
}

// ------------------------------------------------------------- inodes / bitmaps
void FileSystem::checkData(uint32_t blk) const {
  if (blk < sb_.data_start || blk >= sb_.total_blocks)
    throw FsError("corrupt file system: block pointer " + std::to_string(blk) + " is out of range");
}

Inode FileSystem::readInode(uint32_t ino) {
  if (ino == 0 || ino > sb_.ninodes) throw FsError("corrupt file system: bad inode number " + std::to_string(ino));
  uint32_t blk = sb_.itable_start + ino / INODES_PER_BLOCK;
  Block b = viewBlk(blk);
  Inode in;
  in.decode(&b[(ino % INODES_PER_BLOCK) * INODE_SIZE]);
  return in;
}

void FileSystem::writeInode(uint32_t ino, const Inode& in) {
  if (ino == 0 || ino > sb_.ninodes) throw FsError("bad inode number " + std::to_string(ino));
  Block& b = mod(sb_.itable_start + ino / INODES_PER_BLOCK);
  in.encode(&b[(ino % INODES_PER_BLOCK) * INODE_SIZE]);
}

uint32_t FileSystem::allocInode() {
  for (uint32_t bi = 0; bi < sb_.ibmap_blocks; ++bi) {
    Block tmp;
    const Block& bm = viewRef(sb_.ibmap_start + bi, tmp);
    for (uint32_t bit = 0; bit < BITS_PER_BLOCK; ++bit) {
      uint64_t ino = static_cast<uint64_t>(bi) * BITS_PER_BLOCK + bit;
      if (ino > sb_.ninodes) break;
      if ((bit & 7) == 0 && bm[bit >> 3] == 0xFF) {
        bit += 7;
        continue;
      }
      if (!bitGet(bm, bit)) {
        Block& m = mod(sb_.ibmap_start + bi);
        bitSet(m, bit, true);
        return static_cast<uint32_t>(ino);
      }
    }
  }
  throw FsError("no free inodes");
}

void FileSystem::freeInode(uint32_t ino) {
  if (ino == 0 || ino > sb_.ninodes) throw FsError("bad inode number " + std::to_string(ino));
  Block& m = mod(sb_.ibmap_start + ino / BITS_PER_BLOCK);
  bitSet(m, ino % BITS_PER_BLOCK, false);
}

std::vector<uint32_t> FileSystem::allocDataBlocks(uint32_t n) {
  std::vector<uint32_t> out;
  if (n == 0) return out;
  out.reserve(n);
  const uint32_t total = sb_.dataBlocks();
  Block tmp;
  uint32_t curBm = UINT32_MAX;
  const Block* bm = nullptr;
  uint32_t idx = 0;
  while (out.size() < n && idx < total) {
    uint32_t bmIdx = idx / BITS_PER_BLOCK;
    if (bmIdx != curBm) {
      bm = &viewRef(sb_.bbmap_start + bmIdx, tmp);
      curBm = bmIdx;
    }
    uint32_t bit = idx % BITS_PER_BLOCK;
    if ((bit & 7) == 0 && idx + 8 <= total && (*bm)[bit >> 3] == 0xFF) {
      idx += 8;
      continue;
    }
    if (!bitGet(*bm, bit)) {
      Block& m = mod(sb_.bbmap_start + bmIdx);
      bitSet(m, bit, true);
      bm = &m;  // the transaction copy is now authoritative
      out.push_back(sb_.data_start + idx);
    }
    ++idx;
  }
  if (out.size() < n) throw FsError("no space left on device");
  return out;
}

void FileSystem::freeDataBlock(uint32_t blk) {
  checkData(blk);
  uint32_t idx = blk - sb_.data_start;
  Block& m = mod(sb_.bbmap_start + idx / BITS_PER_BLOCK);
  bitSet(m, idx % BITS_PER_BLOCK, false);
}

// ------------------------------------------------------------------ file blocks
std::vector<uint32_t> FileSystem::fileBlocks(const Inode& in) {
  uint32_t nb = in.nblocks();
  if (nb > MAX_FILE_BLOCKS) throw FsError("corrupt file system: inode size too large");
  std::vector<uint32_t> out;
  out.reserve(nb);
  Block ib;
  for (uint32_t i = 0; i < nb; ++i) {
    uint32_t p;
    if (i < NDIRECT) {
      p = in.direct[i];
    } else {
      if (ib.empty()) {
        if (in.indirect == 0) throw FsError("corrupt file system: missing indirect block");
        checkData(in.indirect);
        ib = viewBlk(in.indirect);
      }
      p = get32(&ib[4 * (i - NDIRECT)]);
    }
    checkData(p);
    out.push_back(p);
  }
  return out;
}

void FileSystem::freeFileBlocks(Inode& in) {
  std::vector<uint32_t> blocks = fileBlocks(in);
  for (uint32_t b : blocks) freeDataBlock(b);
  if (in.indirect != 0) {
    freeDataBlock(in.indirect);
    in.indirect = 0;
  }
  for (uint32_t i = 0; i < NDIRECT; ++i) in.direct[i] = 0;
}

// ------------------------------------------------------------------------ paths
std::vector<std::string> FileSystem::splitPath(const std::string& path) {
  if (path.empty() || path[0] != '/') throw FsError("path must be absolute: '" + path + "'");
  std::vector<std::string> comps;
  std::string cur;
  for (size_t i = 0; i <= path.size(); ++i) {
    if (i == path.size() || path[i] == '/') {
      if (!cur.empty()) {
        if (cur == "." || cur == "..") throw FsError("'.' and '..' are not allowed in file system paths");
        if (cur.size() > NAME_MAX_LEN)
          throw FsError("name too long (maximum " + std::to_string(NAME_MAX_LEN) + " characters): " + cur);
        comps.push_back(cur);
        cur.clear();
      }
    } else {
      cur += path[i];
    }
  }
  return comps;
}

static std::string joinPath(const std::vector<std::string>& c, size_t count) {
  std::string s;
  for (size_t i = 0; i < count; ++i) s += "/" + c[i];
  return s.empty() ? "/" : s;
}

uint32_t FileSystem::lookup(const std::vector<std::string>& comps, size_t count) {
  uint32_t ino = ROOT_INO;
  for (size_t i = 0; i < count; ++i) {
    Inode d = readInode(ino);
    if (d.type != T_DIR) throw FsError("not a directory: " + joinPath(comps, i));
    uint32_t c = dirFind(d, comps[i]);
    if (c == 0) throw FsError("no such file or directory: " + joinPath(comps, i + 1));
    ino = c;
  }
  return ino;
}

uint32_t FileSystem::resolve(const std::string& path) {
  std::vector<std::string> comps = splitPath(path);
  return lookup(comps, comps.size());
}

void FileSystem::resolveParent(const std::string& path, uint32_t& parent, std::string& name) {
  std::vector<std::string> comps = splitPath(path);
  if (comps.empty()) throw FsError("operation not permitted on the root directory");
  parent = lookup(comps, comps.size() - 1);
  Inode p = readInode(parent);
  if (p.type != T_DIR) throw FsError("not a directory: " + joinPath(comps, comps.size() - 1));
  name = comps.back();
}

// ------------------------------------------------------------------ information
FsUsage FileSystem::usage() {
  std::lock_guard<std::mutex> g(mu_);
  requireMounted();
  FsUsage u;
  u.totalBlocks = sb_.total_blocks;
  u.dataBlocks = sb_.dataBlocks();
  u.totalInodes = sb_.ninodes;
  uint32_t usedBlocks = 0;
  for (uint32_t bi = 0; bi < sb_.bbmap_blocks; ++bi) {
    Block b = viewBlk(sb_.bbmap_start + bi);
    for (uint32_t bit = 0; bit < BITS_PER_BLOCK; ++bit) {
      uint64_t idx = static_cast<uint64_t>(bi) * BITS_PER_BLOCK + bit;
      if (idx >= u.dataBlocks) break;
      if (bitGet(b, bit)) ++usedBlocks;
    }
  }
  u.freeBlocks = u.dataBlocks - usedBlocks;
  uint32_t usedInodes = 0;
  for (uint32_t bi = 0; bi < sb_.ibmap_blocks; ++bi) {
    Block b = viewBlk(sb_.ibmap_start + bi);
    for (uint32_t bit = 0; bit < BITS_PER_BLOCK; ++bit) {
      uint64_t ino = static_cast<uint64_t>(bi) * BITS_PER_BLOCK + bit;
      if (ino > sb_.ninodes) break;
      if (ino >= 1 && bitGet(b, bit)) ++usedInodes;
    }
  }
  u.freeInodes = u.totalInodes - usedInodes;
  return u;
}

static std::string hex32(uint32_t v) {
  char buf[16];
  std::snprintf(buf, sizeof buf, "%08x", v);
  return buf;
}

void FileSystem::dumpDir(uint32_t ino, const std::string& path, std::string& out) {
  if (std::count(path.begin(), path.end(), '/') > 64) throw FsError("corrupt file system: directory loop");
  Inode d = readInode(ino);
  auto ents = dirEntries(d);
  for (auto& e : ents) {
    Inode c = readInode(e.second);
    std::string p = path + "/" + e.first;
    if (c.type == T_DIR) {
      out += p + "/ dir\n";
      dumpDir(e.second, p, out);
    } else {
      uint32_t crc = 0;
      uint32_t remaining = c.size;
      Block blk = newBlock();
      for (uint32_t b : fileBlocks(c)) {
        dev_.read(b, blk.data());
        uint32_t n = std::min<uint32_t>(remaining, BLOCK_SIZE);
        crc = crc32(blk.data(), n, crc);
        remaining -= n;
      }
      out += p + " file " + std::to_string(c.size) + " " + hex32(crc) + "\n";
    }
  }
}

std::string FileSystem::dumpTree() {
  std::lock_guard<std::mutex> g(mu_);
  requireMounted();
  std::string out;
  dumpDir(ROOT_INO, "", out);
  return out;
}

std::string FileSystem::journalStatus() {
  std::lock_guard<std::mutex> g(mu_);
  std::ostringstream os;
  os << "journal: " << (journal_ ? "ON" : "OFF") << ", " << sb_.journal_blocks << " blocks ("
     << jsb_.log_blocks << " log blocks, up to " << maxTxnBlocks() << " metadata blocks per transaction)"
     << ", last checkpointed transaction #" << jsb_.last_ckpt_seq;
  return os.str();
}

}  // namespace jfs
