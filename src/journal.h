// JournalFS - on-disk journal records shared by the file system and fsck.
//
// Journal area layout (journal_blocks blocks starting at superblock.journal_start):
//
//   [ JSB ][ DESC ][ data 1 ] ... [ data n ][ COMMIT ] ...unused...
//
//   JSB     journal superblock: log size and last_ckpt_seq (the last transaction whose
//           blocks are known to be in their final places)
//   DESC    magic | n | seq | target block numbers
//   data i  full image of the i-th metadata block of the transaction
//   COMMIT  magic | n | seq | CRC-32 over DESC and all data blocks
//
// A transaction exists on disk "for real" only when its COMMIT block is valid. Only the
// transaction numbered last_ckpt_seq + 1 can be pending: older ones are finished.
#pragma once

#include <vector>

#include "device.h"
#include "layout.h"

namespace jfs {

// Largest number of blocks a DESC block can list. Kept small enough that the whole DESC
// header stays inside the first 2 KB of the block, so a torn write cannot split it.
constexpr uint32_t DESC_MAX_TARGETS = 500;

struct PendingTxn {
  bool haveDesc = false;    // a descriptor with the expected sequence number exists
  bool committed = false;   // ... and its commit block is valid (CRC matches)
  uint64_t seq = 0;
  std::vector<uint32_t> targets;
  std::vector<Block> data;
};

// Reads the journal and reports the transaction that follows jsb.last_ckpt_seq, if any.
PendingTxn readPendingTxn(BlockDevice& dev, const Superblock& sb, const JournalSB& jsb);

}  // namespace jfs
