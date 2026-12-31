#include "layout.h"

#include <algorithm>
#include <cstring>

namespace jfs {

// ------------------------------------------------------------------- CRC-32
static const uint32_t* crcTable() {
  static uint32_t table[256];
  static const bool init = [] {
    for (uint32_t i = 0; i < 256; ++i) {
      uint32_t c = i;
      for (int k = 0; k < 8; ++k) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
      table[i] = c;
    }
    return true;
  }();
  (void)init;
  return table;
}

uint32_t crc32(const uint8_t* data, size_t len, uint32_t prev) {
  const uint32_t* t = crcTable();
  uint32_t c = ~prev;
  for (size_t i = 0; i < len; ++i) c = t[(c ^ data[i]) & 0xFF] ^ (c >> 8);
  return ~c;
}

// --------------------------------------------------------------- superblock
static uint32_t ceilDiv(uint32_t a, uint32_t b) { return (a + b - 1) / b; }

void Superblock::encode(Block& blk) const {
  std::fill(blk.begin(), blk.end(), 0);
  uint8_t* p = blk.data();
  put32(p + 0, FS_MAGIC);
  put32(p + 4, FS_VERSION);
  put32(p + 8, BLOCK_SIZE);
  put32(p + 12, total_blocks);
  put32(p + 16, journal_start);
  put32(p + 20, journal_blocks);
  put32(p + 24, ibmap_start);
  put32(p + 28, ibmap_blocks);
  put32(p + 32, bbmap_start);
  put32(p + 36, bbmap_blocks);
  put32(p + 40, itable_start);
  put32(p + 44, itable_blocks);
  put32(p + 48, data_start);
  put32(p + 52, ninodes);
  put32(p + 56, root_ino);
  put32(p + 60, state);
  put32(p + 64, mount_count);
}

bool Superblock::decode(const Block& blk) {
  const uint8_t* p = blk.data();
  if (get32(p + 0) != FS_MAGIC) return false;
  if (get32(p + 4) != FS_VERSION) return false;
  if (get32(p + 8) != BLOCK_SIZE) return false;
  total_blocks = get32(p + 12);
  journal_start = get32(p + 16);
  journal_blocks = get32(p + 20);
  ibmap_start = get32(p + 24);
  ibmap_blocks = get32(p + 28);
  bbmap_start = get32(p + 32);
  bbmap_blocks = get32(p + 36);
  itable_start = get32(p + 40);
  itable_blocks = get32(p + 44);
  data_start = get32(p + 48);
  ninodes = get32(p + 52);
  root_ino = get32(p + 56);
  state = get32(p + 60);
  mount_count = get32(p + 64);
  return true;
}

bool Superblock::geometryOk(uint32_t device_blocks, std::string* why) const {
  auto fail = [&](const char* m) {
    if (why) *why = m;
    return false;
  };
  if (total_blocks == 0 || total_blocks > device_blocks) return fail("total_blocks exceeds the device size");
  if (journal_start != 1) return fail("journal must start at block 1");
  if (journal_blocks < MIN_JOURNAL_BLOCKS) return fail("journal too small");
  if (ibmap_start != journal_start + journal_blocks) return fail("inode bitmap misplaced");
  if (bbmap_start != ibmap_start + ibmap_blocks) return fail("block bitmap misplaced");
  if (itable_start != bbmap_start + bbmap_blocks) return fail("inode table misplaced");
  if (data_start != itable_start + itable_blocks) return fail("data region misplaced");
  if (data_start >= total_blocks) return fail("no data region");
  if (ninodes < 1) return fail("no inodes");
  if (root_ino != ROOT_INO) return fail("unexpected root inode");
  if (static_cast<uint64_t>(ibmap_blocks) * BITS_PER_BLOCK < static_cast<uint64_t>(ninodes) + 1)
    return fail("inode bitmap too small");
  if (static_cast<uint64_t>(itable_blocks) * INODES_PER_BLOCK < static_cast<uint64_t>(ninodes) + 1)
    return fail("inode table too small");
  if (static_cast<uint64_t>(bbmap_blocks) * BITS_PER_BLOCK < dataBlocks()) return fail("block bitmap too small");
  return true;
}

bool Superblock::compute(uint32_t total_blocks, uint32_t ninodes, uint32_t journal_blocks,
                         Superblock& out, std::string& err) {
  if (journal_blocks < MIN_JOURNAL_BLOCKS) {
    err = "journal must have at least " + std::to_string(MIN_JOURNAL_BLOCKS) + " blocks";
    return false;
  }
  if (ninodes < 1) {
    err = "need at least one inode";
    return false;
  }
  Superblock s;
  s.total_blocks = total_blocks;
  s.journal_start = 1;
  s.journal_blocks = journal_blocks;
  s.ninodes = ninodes;
  s.ibmap_start = s.journal_start + journal_blocks;
  s.ibmap_blocks = ceilDiv(ninodes + 1, BITS_PER_BLOCK);
  s.bbmap_start = s.ibmap_start + s.ibmap_blocks;
  s.itable_blocks = ceilDiv(ninodes + 1, INODES_PER_BLOCK);
  uint32_t bb = 1;
  for (int iter = 0; iter < 8; ++iter) {
    s.bbmap_blocks = bb;
    s.itable_start = s.bbmap_start + bb;
    s.data_start = s.itable_start + s.itable_blocks;
    if (s.data_start + 8 > total_blocks) {
      err = "image too small: " + std::to_string(total_blocks) + " blocks leave no room for data";
      return false;
    }
    uint32_t need = ceilDiv(total_blocks - s.data_start, BITS_PER_BLOCK);
    if (need == bb) break;
    bb = need;
  }
  s.root_ino = ROOT_INO;
  s.state = STATE_CLEAN;
  out = s;
  return true;
}

// -------------------------------------------------------------------- inode
void Inode::encode(uint8_t* p) const {
  std::memset(p, 0, INODE_SIZE);
  put16(p + 0, type);
  put16(p + 2, links);
  put32(p + 4, size);
  put32(p + 8, mtime);
  for (uint32_t i = 0; i < NDIRECT; ++i) put32(p + 16 + 4 * i, direct[i]);
  put32(p + 64, indirect);
}

void Inode::decode(const uint8_t* p) {
  type = get16(p + 0);
  links = get16(p + 2);
  size = get32(p + 4);
  mtime = get32(p + 8);
  for (uint32_t i = 0; i < NDIRECT; ++i) direct[i] = get32(p + 16 + 4 * i);
  indirect = get32(p + 64);
}

// ---------------------------------------------------------- journal superblock
void JournalSB::encode(Block& blk) const {
  std::fill(blk.begin(), blk.end(), 0);
  put32(blk.data() + 0, JSB_MAGIC);
  put32(blk.data() + 4, FS_VERSION);
  put32(blk.data() + 8, log_blocks);
  put64(blk.data() + 16, last_ckpt_seq);
}

bool JournalSB::decode(const Block& blk) {
  if (get32(blk.data() + 0) != JSB_MAGIC) return false;
  if (get32(blk.data() + 4) != FS_VERSION) return false;
  log_blocks = get32(blk.data() + 8);
  last_ckpt_seq = get64(blk.data() + 16);
  return true;
}

}  // namespace jfs
