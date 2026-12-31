// JournalFS - write-ahead journal: commit, checkpoint and crash recovery.
//
// Commit protocol for one transaction (seq = last_ckpt_seq + 1), n metadata blocks:
//
//   1. write DESC and the n block images into the journal      crash point: journal_after_desc
//   2. BARRIER (also makes the file data written earlier durable: "ordered mode")
//   3. write COMMIT (CRC over DESC + images)                   crash point: journal_after_data
//   4. BARRIER                                   <- the transaction is now committed
//   5. checkpoint: write the blocks to their home places       crash point: journal_after_commit
//        inode table -> home_after_inodes, bitmaps -> home_after_bitmaps,
//        directory/indirect blocks -> home_after_dirs
//   6. BARRIER
//   7. write the journal superblock with last_ckpt_seq = seq   (transaction finished)
//   8. BARRIER                                                 crash point: journal_after_jsb
//
// Recovery (mount after an unclean shutdown): if transaction last_ckpt_seq + 1 has a valid
// COMMIT, redo step 5-8 (replay); otherwise it never committed and is thrown away. Replay
// writes whole blocks, so repeating it any number of times gives the same result.
#include <algorithm>
#include <chrono>
#include <cstring>

#include "fs.h"

namespace jfs {

// ------------------------------------------------------------ reading the journal
PendingTxn readPendingTxn(BlockDevice& dev, const Superblock& sb, const JournalSB& jsb) {
  PendingTxn t;
  if (jsb.log_blocks < 3 || jsb.log_blocks + 1 > sb.journal_blocks) return t;
  const uint32_t base = sb.journal_start + 1;

  Block desc = newBlock();
  dev.read(base, desc.data());
  if (get32(desc.data()) != DESC_MAGIC) return t;
  uint64_t seq = get64(desc.data() + 8);
  if (seq != jsb.last_ckpt_seq + 1) return t;  // belongs to a finished transaction
  uint32_t n = get32(desc.data() + 4);
  uint32_t maxN = std::min<uint32_t>(jsb.log_blocks - 2, DESC_MAX_TARGETS);
  if (n == 0 || n > maxN) return t;

  t.haveDesc = true;
  t.seq = seq;
  t.targets.resize(n);
  bool targetsOk = true;
  for (uint32_t i = 0; i < n; ++i) {
    t.targets[i] = get32(desc.data() + 16 + 4 * i);
    if (t.targets[i] < sb.ibmap_start || t.targets[i] >= sb.total_blocks) targetsOk = false;
  }

  uint32_t crc = crc32(desc.data(), BLOCK_SIZE);
  t.data.assign(n, newBlock());
  for (uint32_t i = 0; i < n; ++i) {
    dev.read(base + 1 + i, t.data[i].data());
    crc = crc32(t.data[i].data(), BLOCK_SIZE, crc);
  }
  Block commit = newBlock();
  dev.read(base + 1 + n, commit.data());
  t.committed = targetsOk && get32(commit.data()) == COMMIT_MAGIC && get32(commit.data() + 4) == n &&
                get64(commit.data() + 8) == seq && get32(commit.data() + 16) == crc;
  return t;
}

// ------------------------------------------------------------------ home writes
int FileSystem::regionOf(uint32_t b) const {
  if (b >= sb_.itable_start && b < sb_.data_start) return 0;  // inode table
  if (b >= sb_.ibmap_start && b < sb_.itable_start) return 1;  // inode + block bitmaps
  return 2;                                                    // directory / indirect blocks
}

void FileSystem::homeWrite(const std::vector<std::pair<uint32_t, const Block*>>& in) {
  std::vector<std::pair<uint32_t, const Block*>> v = in;
  std::sort(v.begin(), v.end(), [&](const auto& a, const auto& b) {
    int ra = regionOf(a.first), rb = regionOf(b.first);
    return ra != rb ? ra < rb : a.first < b.first;
  });
  static const char* const points[3] = {"home_after_inodes", "home_after_bitmaps", "home_after_dirs"};
  size_t i = 0;
  for (int r = 0; r < 3; ++r) {
    while (i < v.size() && regionOf(v[i].first) == r) {
      dev_.write(v[i].first, v[i].second->data());
      stats_.homeWrites++;
      ++i;
    }
    dev_.reachPoint(points[r]);
  }
}

void FileSystem::writeJsb() {
  Block b = newBlock();
  jsb_.encode(b);
  dev_.write(sb_.journal_start, b.data());
  stats_.journalWrites++;
}

// -------------------------------------------------------------- journaled commit
void FileSystem::journalCommit() {
  std::vector<std::pair<uint32_t, const Block*>> blocks;
  blocks.reserve(txn_.size());
  for (const auto& kv : txn_) {
    if (kv.first < sb_.ibmap_start || kv.first >= sb_.total_blocks)
      throw FsError("internal error: transaction contains a non-metadata block " + std::to_string(kv.first));
    blocks.emplace_back(kv.first, &kv.second);
  }
  const uint32_t n = static_cast<uint32_t>(blocks.size());
  if (n > maxTxnBlocks())
    throw FsError("operation changes " + std::to_string(n) + " metadata blocks but the journal holds at most " +
                  std::to_string(maxTxnBlocks()) + " (create the image with a larger journal)");

  const uint64_t seq = jsb_.last_ckpt_seq + 1;

  // 1. descriptor + block images
  Block desc = newBlock();
  put32(desc.data(), DESC_MAGIC);
  put32(desc.data() + 4, n);
  put64(desc.data() + 8, seq);
  for (uint32_t i = 0; i < n; ++i) put32(desc.data() + 16 + 4 * i, blocks[i].first);
  uint32_t crc = crc32(desc.data(), BLOCK_SIZE);
  dev_.write(logBlock(0), desc.data());
  stats_.journalWrites++;
  dev_.reachPoint("journal_after_desc");
  for (uint32_t i = 0; i < n; ++i) {
    dev_.write(logBlock(1 + i), blocks[i].second->data());
    stats_.journalWrites++;
    crc = crc32(blocks[i].second->data(), BLOCK_SIZE, crc);
  }
  // 2. barrier: descriptor, images and the file data written before them are durable
  barrier();
  dev_.reachPoint("journal_after_data");

  // 3-4. commit record, then barrier: from here on the transaction survives a crash
  Block commit = newBlock();
  put32(commit.data(), COMMIT_MAGIC);
  put32(commit.data() + 4, n);
  put64(commit.data() + 8, seq);
  put32(commit.data() + 16, crc);
  dev_.write(logBlock(1 + n), commit.data());
  stats_.journalWrites++;
  barrier();
  dev_.reachPoint("journal_after_commit");

  // 5-6. checkpoint
  homeWrite(blocks);
  barrier();

  // 7-8. transaction finished
  jsb_.last_ckpt_seq = seq;
  writeJsb();
  barrier();
  dev_.reachPoint("journal_after_jsb");
}

// ---------------------------------------------------------- non-journaled commit
// "Journal off" mode: the same metadata blocks are simply written to their final places,
// one after the other. A crash in the middle leaves a half-applied operation behind.
void FileSystem::directCommit() {
  std::vector<std::pair<uint32_t, const Block*>> blocks;
  blocks.reserve(txn_.size());
  for (const auto& kv : txn_) {
    if (kv.first < sb_.ibmap_start || kv.first >= sb_.total_blocks)
      throw FsError("internal error: transaction contains a non-metadata block " + std::to_string(kv.first));
    blocks.emplace_back(kv.first, &kv.second);
  }
  homeWrite(blocks);
  barrier();
}

// -------------------------------------------------------------------- recovery
void FileSystem::recover(MountInfo& info) {
  PendingTxn t = readPendingTxn(dev_, sb_, jsb_);
  if (!t.haveDesc) {
    info.note = "journal empty: nothing to replay";
    return;
  }
  info.seq = t.seq;
  if (!t.committed) {
    // The crash happened before the commit record reached the disk: the operation never
    // happened as far as the file system is concerned. Its blocks were never touched.
    // Mark it finished (last_ckpt_seq = seq) so that the stale descriptor can never be
    // mistaken for a pending transaction again.
    info.discarded = true;
    info.note = "transaction #" + std::to_string(t.seq) + " has no valid commit record: discarded";
    jsb_.last_ckpt_seq = t.seq;
    writeJsb();
    barrier();
    return;
  }
  std::vector<std::pair<uint32_t, const Block*>> blocks;
  for (size_t i = 0; i < t.targets.size(); ++i) blocks.emplace_back(t.targets[i], &t.data[i]);
  homeWrite(blocks);
  barrier();
  jsb_.last_ckpt_seq = t.seq;
  writeJsb();
  barrier();
  info.replayed = true;
  info.blocksReplayed = static_cast<uint32_t>(t.targets.size());
  info.note = "transaction #" + std::to_string(t.seq) + " was committed: replayed " +
              std::to_string(t.targets.size()) + " blocks";
}

// Mounting a dirty image with the journal switched off: whatever is in the journal is
// ignored, and marked as finished so that a later journaled mount cannot replay it on top of
// newer data.
void FileSystem::abandonJournal(MountInfo& info) {
  PendingTxn t = readPendingTxn(dev_, sb_, jsb_);
  if (!t.haveDesc) {
    info.note = "journal off: journal was empty";
    return;
  }
  info.seq = t.seq;
  info.discarded = true;
  info.note = std::string("journal off: ") + (t.committed ? "committed" : "uncommitted") + " transaction #" +
              std::to_string(t.seq) + " ignored";
  jsb_.last_ckpt_seq = t.seq;
  writeJsb();
  barrier();
}

}  // namespace jfs
