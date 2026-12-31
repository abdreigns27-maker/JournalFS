// JournalFS - directories and the public file operations.
//
// Every mutating operation follows the same pattern ("ordered" metadata journaling):
//   1. work out the new metadata in the transaction buffer (nothing on disk changes)
//   2. write new file data straight to its final blocks (they are still marked free on
//      disk, or lie beyond the end of the file, so nothing visible changes)
//   3. commitTxn(): journal the metadata and checkpoint it
// A crash before step 3 completes leaves the old state; after it, the new state.
#include <algorithm>
#include <cstring>

#include "fs.h"

namespace jfs {

// ------------------------------------------------------------------- directories
std::vector<uint32_t> FileSystem::dirBlocks(const Inode& dir) {
  uint32_t nb = dir.nblocks();
  if (nb > NDIRECT) throw FsError("corrupt file system: directory too large");
  std::vector<uint32_t> out;
  for (uint32_t i = 0; i < nb; ++i) {
    checkData(dir.direct[i]);
    out.push_back(dir.direct[i]);
  }
  return out;
}

static std::string entryName(const uint8_t* e) {
  size_t len = 0;
  while (len < DIRENT_SIZE - 4 && e[4 + len] != 0) ++len;
  return std::string(reinterpret_cast<const char*>(e + 4), len);
}

uint32_t FileSystem::dirFind(const Inode& dir, const std::string& name) {
  for (uint32_t blk : dirBlocks(dir)) {
    Block b = viewBlk(blk);
    for (uint32_t i = 0; i < DIRENTS_PER_BLOCK; ++i) {
      const uint8_t* e = &b[i * DIRENT_SIZE];
      uint32_t ino = get32(e);
      if (ino != 0 && entryName(e) == name) return ino;
    }
  }
  return 0;
}

std::vector<std::pair<std::string, uint32_t>> FileSystem::dirEntries(const Inode& dir) {
  std::vector<std::pair<std::string, uint32_t>> out;
  for (uint32_t blk : dirBlocks(dir)) {
    Block b = viewBlk(blk);
    for (uint32_t i = 0; i < DIRENTS_PER_BLOCK; ++i) {
      const uint8_t* e = &b[i * DIRENT_SIZE];
      uint32_t ino = get32(e);
      if (ino != 0) out.emplace_back(entryName(e), ino);
    }
  }
  std::sort(out.begin(), out.end());
  return out;
}

bool FileSystem::dirEmpty(const Inode& dir) {
  for (uint32_t blk : dirBlocks(dir)) {
    Block b = viewBlk(blk);
    for (uint32_t i = 0; i < DIRENTS_PER_BLOCK; ++i)
      if (get32(&b[i * DIRENT_SIZE]) != 0) return false;
  }
  return true;
}

void FileSystem::dirAdd(uint32_t dirIno, const std::string& name, uint32_t child) {
  if (name.empty() || name.size() > NAME_MAX_LEN) throw FsError("invalid file name");
  Inode d = readInode(dirIno);
  if (d.type != T_DIR) throw FsError("not a directory");
  auto put = [&](Block& b, uint32_t slot) {
    uint8_t* e = &b[slot * DIRENT_SIZE];
    std::memset(e, 0, DIRENT_SIZE);
    put32(e, child);
    std::memcpy(e + 4, name.data(), name.size());
  };
  // first free slot in an existing block
  for (uint32_t blk : dirBlocks(d)) {
    Block v = viewBlk(blk);
    for (uint32_t i = 0; i < DIRENTS_PER_BLOCK; ++i) {
      if (get32(&v[i * DIRENT_SIZE]) == 0) {
        put(mod(blk), i);
        d.mtime = nowTimestamp();
        writeInode(dirIno, d);
        return;
      }
    }
  }
  // directory is full: grow it by one block
  if (d.nblocks() >= NDIRECT) throw FsError("directory is full (maximum " + std::to_string(NDIRECT * DIRENTS_PER_BLOCK) + " entries)");
  uint32_t nblk = allocDataBlocks(1)[0];
  Block nb = newBlock();
  put(nb, 0);
  putBlk(nblk, nb);
  d.direct[d.nblocks()] = nblk;
  d.size += BLOCK_SIZE;
  d.mtime = nowTimestamp();
  writeInode(dirIno, d);
}

void FileSystem::dirRemove(uint32_t dirIno, const std::string& name) {
  Inode d = readInode(dirIno);
  for (uint32_t blk : dirBlocks(d)) {
    Block v = viewBlk(blk);
    for (uint32_t i = 0; i < DIRENTS_PER_BLOCK; ++i) {
      const uint8_t* e = &v[i * DIRENT_SIZE];
      if (get32(e) != 0 && entryName(e) == name) {
        Block& m = mod(blk);
        std::memset(&m[i * DIRENT_SIZE], 0, DIRENT_SIZE);
        d.mtime = nowTimestamp();
        writeInode(dirIno, d);
        return;
      }
    }
  }
  throw FsError("internal error: directory entry '" + name + "' not found");
}

// -------------------------------------------------------------------- operations
void FileSystem::mkdir(const std::string& path) {
  std::lock_guard<std::mutex> g(mu_);
  requireMounted();
  TxnGuard tg(*this);
  uint32_t parent;
  std::string name;
  resolveParent(path, parent, name);
  if (dirFind(readInode(parent), name)) throw FsError("already exists: " + path);
  uint32_t ino = allocInode();
  Inode d;
  d.type = T_DIR;
  d.links = 1;
  d.mtime = nowTimestamp();
  writeInode(ino, d);
  dirAdd(parent, name, ino);
  commitTxn();
}

void FileSystem::rmdir(const std::string& path) {
  std::lock_guard<std::mutex> g(mu_);
  requireMounted();
  TxnGuard tg(*this);
  uint32_t parent;
  std::string name;
  resolveParent(path, parent, name);
  uint32_t ino = dirFind(readInode(parent), name);
  if (!ino) throw FsError("no such file or directory: " + path);
  Inode d = readInode(ino);
  if (d.type != T_DIR) throw FsError("not a directory: " + path);
  if (!dirEmpty(d)) throw FsError("directory not empty: " + path);
  freeFileBlocks(d);
  writeInode(ino, Inode());
  freeInode(ino);
  dirRemove(parent, name);
  commitTxn();
}

void FileSystem::createFile(const std::string& path) {
  std::lock_guard<std::mutex> g(mu_);
  requireMounted();
  TxnGuard tg(*this);
  writeFileLocked(path, std::string(), true);
}

void FileSystem::writeFile(const std::string& path, const std::string& data) {
  std::lock_guard<std::mutex> g(mu_);
  requireMounted();
  TxnGuard tg(*this);
  writeFileLocked(path, data, false);
}

// Creates or replaces a file. The new contents always go to freshly allocated blocks
// (copy-on-write), so the old contents stay intact until the transaction commits.
void FileSystem::writeFileLocked(const std::string& path, const std::string& data, bool mustCreate) {
  if (data.size() > MAX_FILE_SIZE)
    throw FsError("file too large (maximum " + std::to_string(MAX_FILE_SIZE) + " bytes)");
  uint32_t parent;
  std::string name;
  resolveParent(path, parent, name);
  uint32_t existing = dirFind(readInode(parent), name);
  Inode oldIn;
  if (existing) {
    if (mustCreate) throw FsError("already exists: " + path);
    oldIn = readInode(existing);
    if (oldIn.type != T_FILE) throw FsError("is a directory: " + path);
  }

  const uint32_t size = static_cast<uint32_t>(data.size());
  const uint32_t nb = (size + BLOCK_SIZE - 1) / BLOCK_SIZE;
  const bool needInd = nb > NDIRECT;

  // allocate before freeing the old blocks, so the new copy can never overlap the old one
  std::vector<uint32_t> blocks = allocDataBlocks(nb + (needInd ? 1 : 0));
  Inode in;
  in.type = T_FILE;
  in.links = 1;
  in.size = size;
  in.mtime = nowTimestamp();
  Block ind;
  if (needInd) {
    in.indirect = blocks[nb];
    ind = newBlock();
  }
  for (uint32_t i = 0; i < nb; ++i) {
    if (i < NDIRECT) in.direct[i] = blocks[i];
    else put32(&ind[4 * (i - NDIRECT)], blocks[i]);
  }

  // file data goes straight to its final blocks
  Block buf = newBlock();
  for (uint32_t i = 0; i < nb; ++i) {
    std::fill(buf.begin(), buf.end(), 0);
    size_t off = static_cast<size_t>(i) * BLOCK_SIZE;
    std::memcpy(buf.data(), data.data() + off, std::min<size_t>(BLOCK_SIZE, data.size() - off));
    dev_.write(blocks[i], buf.data());
    stats_.dataWrites++;
  }
  if (needInd) putBlk(in.indirect, ind);

  if (existing) {
    freeFileBlocks(oldIn);
    writeInode(existing, in);
  } else {
    uint32_t ino = allocInode();
    writeInode(ino, in);
    dirAdd(parent, name, ino);
  }
  commitTxn();
}

void FileSystem::appendFile(const std::string& path, const std::string& data) {
  std::lock_guard<std::mutex> g(mu_);
  requireMounted();
  TxnGuard tg(*this);
  uint32_t parent;
  std::string name;
  resolveParent(path, parent, name);
  uint32_t ino = dirFind(readInode(parent), name);
  if (!ino) {
    writeFileLocked(path, data, false);
    return;
  }
  Inode in = readInode(ino);
  if (in.type != T_FILE) throw FsError("is a directory: " + path);
  if (data.empty()) return;
  if (static_cast<uint64_t>(in.size) + data.size() > MAX_FILE_SIZE)
    throw FsError("file too large (maximum " + std::to_string(MAX_FILE_SIZE) + " bytes)");

  const uint32_t oldSize = in.size;
  const uint32_t newSize = oldSize + static_cast<uint32_t>(data.size());
  const uint32_t oldNb = in.nblocks();
  const uint32_t newNb = (newSize + BLOCK_SIZE - 1) / BLOCK_SIZE;
  const bool needNewInd = newNb > NDIRECT && in.indirect == 0;

  std::vector<uint32_t> oldBlocks = fileBlocks(in);
  std::vector<uint32_t> fresh = allocDataBlocks((newNb - oldNb) + (needNewInd ? 1 : 0));

  // Write the data. The partial last block is rewritten in place: only its unused tail
  // (beyond the current end of the file) changes, so the visible contents stay the same.
  size_t consumed = 0;
  Block buf = newBlock();
  uint32_t rem = oldSize % BLOCK_SIZE;
  if (rem != 0) {
    uint32_t last = oldBlocks.back();
    dev_.read(last, buf.data());
    size_t take = std::min<size_t>(BLOCK_SIZE - rem, data.size());
    std::memcpy(&buf[rem], data.data(), take);
    dev_.write(last, buf.data());
    stats_.dataWrites++;
    consumed = take;
  }
  for (uint32_t i = 0; i < newNb - oldNb; ++i) {
    std::fill(buf.begin(), buf.end(), 0);
    size_t take = std::min<size_t>(BLOCK_SIZE, data.size() - consumed);
    std::memcpy(buf.data(), data.data() + consumed, take);
    consumed += take;
    dev_.write(fresh[i], buf.data());
    stats_.dataWrites++;
  }

  // pointers
  Block ind;
  bool indChanged = false;
  if (newNb > NDIRECT) {
    if (needNewInd) {
      in.indirect = fresh[newNb - oldNb];
      ind = newBlock();
    } else {
      checkData(in.indirect);
      ind = viewBlk(in.indirect);
    }
    indChanged = true;
  }
  for (uint32_t i = oldNb; i < newNb; ++i) {
    uint32_t blk = fresh[i - oldNb];
    if (i < NDIRECT) in.direct[i] = blk;
    else put32(&ind[4 * (i - NDIRECT)], blk);
  }
  if (indChanged) putBlk(in.indirect, ind);
  in.size = newSize;
  in.mtime = nowTimestamp();
  writeInode(ino, in);
  commitTxn();
}

std::string FileSystem::readFile(const std::string& path) {
  std::lock_guard<std::mutex> g(mu_);
  requireMounted();
  uint32_t ino = resolve(path);
  Inode in = readInode(ino);
  if (in.type != T_FILE) throw FsError("is a directory: " + path);
  std::string out;
  out.resize(in.size);
  Block buf = newBlock();
  size_t pos = 0;
  for (uint32_t blk : fileBlocks(in)) {
    dev_.read(blk, buf.data());
    size_t take = std::min<size_t>(BLOCK_SIZE, in.size - pos);
    std::memcpy(&out[pos], buf.data(), take);
    pos += take;
  }
  return out;
}

void FileSystem::removeFile(const std::string& path) {
  std::lock_guard<std::mutex> g(mu_);
  requireMounted();
  TxnGuard tg(*this);
  uint32_t parent;
  std::string name;
  resolveParent(path, parent, name);
  uint32_t ino = dirFind(readInode(parent), name);
  if (!ino) throw FsError("no such file or directory: " + path);
  Inode in = readInode(ino);
  if (in.type != T_FILE) throw FsError("is a directory: " + path + " (use rmdir)");
  freeFileBlocks(in);
  writeInode(ino, Inode());
  freeInode(ino);
  dirRemove(parent, name);
  commitTxn();
}

void FileSystem::rename(const std::string& from, const std::string& to) {
  std::lock_guard<std::mutex> g(mu_);
  requireMounted();
  TxnGuard tg(*this);
  uint32_t pf, pt;
  std::string nf, nt;
  resolveParent(from, pf, nf);
  uint32_t ino = dirFind(readInode(pf), nf);
  if (!ino) throw FsError("no such file or directory: " + from);
  resolveParent(to, pt, nt);
  if (dirFind(readInode(pt), nt)) throw FsError("destination already exists: " + to);
  // a directory must not be moved into itself
  std::vector<std::string> cf = splitPath(from), ct = splitPath(to);
  if (ct.size() > cf.size() && std::equal(cf.begin(), cf.end(), ct.begin()))
    throw FsError("cannot move a directory into itself");
  dirAdd(pt, nt, ino);
  dirRemove(pf, nf);
  commitTxn();
}

StatInfo FileSystem::stat(const std::string& path) {
  std::lock_guard<std::mutex> g(mu_);
  requireMounted();
  uint32_t ino = resolve(path);
  Inode in = readInode(ino);
  StatInfo s;
  s.ino = ino;
  s.type = in.type;
  s.links = in.links;
  s.size = in.size;
  s.mtime = in.mtime;
  s.blocks = in.nblocks() + (in.indirect ? 1 : 0);
  return s;
}

std::vector<DirEntryInfo> FileSystem::list(const std::string& path) {
  std::lock_guard<std::mutex> g(mu_);
  requireMounted();
  uint32_t ino = resolve(path);
  Inode d = readInode(ino);
  if (d.type != T_DIR) throw FsError("not a directory: " + path);
  std::vector<DirEntryInfo> out;
  for (auto& e : dirEntries(d)) {
    Inode c = readInode(e.second);
    DirEntryInfo info;
    info.name = e.first;
    info.ino = e.second;
    info.type = c.type;
    info.size = c.size;
    out.push_back(info);
  }
  return out;
}

bool FileSystem::exists(const std::string& path) {
  std::lock_guard<std::mutex> g(mu_);
  requireMounted();
  try {
    resolve(path);
    return true;
  } catch (const FsError&) {
    return false;
  }
}

}  // namespace jfs
