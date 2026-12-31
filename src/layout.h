// JournalFS - on-disk layout and encoding helpers.
//
// All multi-byte integers are stored little-endian and encoded by hand, so the
// image format does not depend on struct padding or on the host CPU.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace jfs {

// ---------------------------------------------------------------- constants
constexpr uint32_t BLOCK_SIZE = 4096;
constexpr uint32_t FS_MAGIC = 0x3153464A;      // "JFS1"
constexpr uint32_t FS_VERSION = 1;
constexpr uint32_t JSB_MAGIC = 0x4A53424A;     // journal superblock
constexpr uint32_t DESC_MAGIC = 0x4A444553;    // transaction descriptor block
constexpr uint32_t COMMIT_MAGIC = 0x4A434F4D;  // transaction commit block

constexpr uint32_t INODE_SIZE = 128;
constexpr uint32_t INODES_PER_BLOCK = BLOCK_SIZE / INODE_SIZE;  // 32
constexpr uint32_t NDIRECT = 12;
constexpr uint32_t PTRS_PER_BLOCK = BLOCK_SIZE / 4;             // 1024
constexpr uint32_t MAX_FILE_BLOCKS = NDIRECT + PTRS_PER_BLOCK;  // 1036
constexpr uint64_t MAX_FILE_SIZE = static_cast<uint64_t>(MAX_FILE_BLOCKS) * BLOCK_SIZE;

constexpr uint32_t DIRENT_SIZE = 32;
constexpr uint32_t DIRENTS_PER_BLOCK = BLOCK_SIZE / DIRENT_SIZE;  // 128
constexpr uint32_t NAME_MAX_LEN = 27;                             // + NUL = 28 bytes

constexpr uint32_t ROOT_INO = 1;
constexpr uint32_t BITS_PER_BLOCK = BLOCK_SIZE * 8;
constexpr uint32_t DEFAULT_JOURNAL_BLOCKS = 64;  // 1 journal superblock + 63 log blocks
constexpr uint32_t MIN_JOURNAL_BLOCKS = 8;

enum InodeType : uint16_t { T_FREE = 0, T_FILE = 1, T_DIR = 2 };
enum FsState : uint32_t { STATE_DIRTY = 0, STATE_CLEAN = 1 };

using Block = std::vector<uint8_t>;
inline Block newBlock() { return Block(BLOCK_SIZE, 0); }

// ------------------------------------------------------------ byte helpers
inline void put16(uint8_t* p, uint16_t v) {
  p[0] = static_cast<uint8_t>(v & 0xFF);
  p[1] = static_cast<uint8_t>(v >> 8);
}
inline void put32(uint8_t* p, uint32_t v) {
  for (int i = 0; i < 4; ++i) p[i] = static_cast<uint8_t>((v >> (8 * i)) & 0xFF);
}
inline void put64(uint8_t* p, uint64_t v) {
  for (int i = 0; i < 8; ++i) p[i] = static_cast<uint8_t>((v >> (8 * i)) & 0xFF);
}
inline uint16_t get16(const uint8_t* p) {
  return static_cast<uint16_t>(p[0] | (p[1] << 8));
}
inline uint32_t get32(const uint8_t* p) {
  uint32_t v = 0;
  for (int i = 0; i < 4; ++i) v |= static_cast<uint32_t>(p[i]) << (8 * i);
  return v;
}
inline uint64_t get64(const uint8_t* p) {
  uint64_t v = 0;
  for (int i = 0; i < 8; ++i) v |= static_cast<uint64_t>(p[i]) << (8 * i);
  return v;
}

inline bool bitGet(const Block& b, uint32_t i) { return (b[i >> 3] >> (i & 7)) & 1; }
inline void bitSet(Block& b, uint32_t i, bool v) {
  if (v) b[i >> 3] = static_cast<uint8_t>(b[i >> 3] | (1u << (i & 7)));
  else b[i >> 3] = static_cast<uint8_t>(b[i >> 3] & ~(1u << (i & 7)));
}

// CRC-32 (IEEE 802.3). Pass the previous result as `prev` to checksum in pieces.
uint32_t crc32(const uint8_t* data, size_t len, uint32_t prev = 0);

// -------------------------------------------------------------- superblock
struct Superblock {
  uint32_t total_blocks = 0;
  uint32_t journal_start = 0;
  uint32_t journal_blocks = 0;
  uint32_t ibmap_start = 0;
  uint32_t ibmap_blocks = 0;
  uint32_t bbmap_start = 0;
  uint32_t bbmap_blocks = 0;
  uint32_t itable_start = 0;
  uint32_t itable_blocks = 0;
  uint32_t data_start = 0;
  uint32_t ninodes = 0;
  uint32_t root_ino = ROOT_INO;
  uint32_t state = STATE_CLEAN;
  uint32_t mount_count = 0;

  uint32_t dataBlocks() const { return total_blocks - data_start; }
  void encode(Block& blk) const;
  bool decode(const Block& blk);  // false if magic/version are wrong
  // Checks that the regions are laid out consistently inside `device_blocks`.
  bool geometryOk(uint32_t device_blocks, std::string* why) const;
  // Computes the region layout for a device of `total_blocks` blocks.
  static bool compute(uint32_t total_blocks, uint32_t ninodes, uint32_t journal_blocks,
                      Superblock& out, std::string& err);
};

// ------------------------------------------------------------------- inode
struct Inode {
  uint16_t type = T_FREE;
  uint16_t links = 0;
  uint32_t size = 0;
  uint32_t mtime = 0;
  uint32_t direct[NDIRECT] = {0};
  uint32_t indirect = 0;

  // 64-bit arithmetic: a damaged size near 2^32 must not wrap around to a small number
  uint32_t nblocks() const { return static_cast<uint32_t>((static_cast<uint64_t>(size) + BLOCK_SIZE - 1) / BLOCK_SIZE); }
  void encode(uint8_t* p) const;       // writes INODE_SIZE bytes
  void decode(const uint8_t* p);
};

// -------------------------------------------------------- journal records
struct JournalSB {
  uint32_t log_blocks = 0;        // blocks available after the journal superblock
  uint64_t last_ckpt_seq = 0;     // highest transaction fully checkpointed
  void encode(Block& blk) const;
  bool decode(const Block& blk);
};

}  // namespace jfs
