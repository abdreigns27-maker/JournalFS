// JournalFS - fsck: an independent consistency checker and repair tool.
//
// fsck reads the raw image only (it shares no code with the FileSystem class apart from
// the on-disk layout and the journal reader), so a bug in the file system cannot hide
// itself from the checker.
//
// Error codes
//   SB_BAD            superblock unreadable or inconsistent (fatal)
//   JSB_BAD           journal superblock unreadable
//   ROOT_BAD          inode 1 is not a directory (fatal)
//   INODE_BAD_TYPE    inode type is not free / file / directory
//   INODE_BAD_PTR     a block pointer or the size of an inode is out of range
//   DIR_SIZE          directory size is not a multiple of the block size
//   DIR_BAD_ENTRY     directory entry with an empty or invalid name
//   DIR_DUP_NAME      two entries with the same name in one directory
//   DIR_DANGLING      entry that points to a free or non-existent inode
//   DIR_MULTI_LINK    directory reachable by two paths (or a loop)
//   ORPHAN            inode in use that no directory refers to
//   LINK_COUNT        inode link count differs from the number of references
//   INODE_UNMARKED    inode in use but marked free in the inode bitmap
//   INODE_LEAK        inode marked used in the bitmap but not in use
//   BLOCK_UNMARKED    block in use but marked free in the block bitmap
//   BLOCK_LEAK        block marked used in the bitmap but not owned by any inode
//   BLOCK_DUP         one block owned by two inodes (or twice by one)
// Warnings (not inconsistencies of the metadata)
//   DIRTY_FLAG        the file system was not cleanly unmounted
//   JOURNAL_PENDING   a transaction is waiting in the journal
#pragma once

#include <map>
#include <string>
#include <vector>

#include "device.h"

namespace jfs {

struct FsckIssue {
  bool warning = false;
  std::string code;
  std::string message;
  bool fixed = false;
};

struct FsckReport {
  bool fatal = false;     // the image cannot be checked at all
  bool repaired = false;  // repair mode was requested and ran
  std::vector<FsckIssue> issues;           // the first pass (at most a few per code)
  std::map<std::string, uint32_t> counts;  // how many of each code were found in the first pass
  std::map<std::string, uint32_t> fixedCounts;
  std::map<std::string, uint32_t> afterCounts;  // repair mode: what the re-check still finds
  uint32_t files = 0, dirs = 0, inodesUsed = 0, blocksUsed = 0;
  uint32_t totalInodes = 0, dataBlocks = 0;

  static bool isWarningCode(const std::string& code) { return code == "DIRTY_FLAG" || code == "JOURNAL_PENDING"; }
  uint32_t errorCount() const;        // first pass
  uint32_t warningCount() const;      // first pass
  uint32_t remainingErrors() const;   // after repair (or the first pass when not repairing)
  bool hasCode(const std::string& code) const;
  bool clean() const { return !fatal && remainingErrors() == 0; }   // consistent (warnings allowed)
  bool pristine() const { return clean() && warningCount() == 0; }  // consistent and cleanly unmounted
  std::string toString() const;
};

// Checks (repair == false) or checks and repairs (repair == true) the image.
FsckReport fsck(BlockDevice& dev, bool repair = false);

}  // namespace jfs
