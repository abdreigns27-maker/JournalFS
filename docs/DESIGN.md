# JournalFS design

This document is the specification of what the code in `src/` does. Section numbers are referred to
from the viva guide and the report.

## 1. Goals and scope

* Show, with a working system, **why** a file system needs a journal and **how** a journal makes every
  operation atomic across power failures.
* Everything that matters is measurable: crashes can be injected at every write, and an independent
  checker (`fsck`) judges the result.
* Out of scope: permissions, hard/symbolic links, extents, caching policies, multi-journal or
  fine-grained concurrency, data journaling.

## 2. Layers

```
Shell / scripts            shell.cpp, main.cpp      user interface, crash commands, expect
FileSystem                 fs_core.cpp, fs_ops.cpp  paths, inodes, directories, allocation, transactions
Journal                    journal.cpp              commit protocol, checkpoint, replay, discard
BlockDevice                device.cpp               4 KB blocks in a file or in memory + failure injection
fsck                       fsck.cpp                 independent checker/repairer (shares only layout + journal reader)
```

Only `BlockDevice` reads or writes the image. The file system never catches `CrashException`: it models
the machine stopping, and only the shell / test harness handle it.

## 3. On-disk format (version 1)

All integers are little-endian and encoded byte by byte (`put32`, `get32` ...), so the image does not depend on
the compiler, padding or CPU. Block size 4096.

| Region | Blocks | Content |
|---|---|---|
| superblock | 0 | magic `JFS1`, version, region starts/sizes, `ninodes`, root inode, state (clean/dirty), mount count |
| journal | 1 .. | block 1 = journal superblock (JSB); the rest (default 63) is the log |
| inode bitmap | | bit i = inode i in use (bit 0 reserved) |
| block bitmap | | bit i = data block i in use |
| inode table | | 32 inodes of 128 bytes per block |
| data region | | file data, directory blocks, indirect blocks |

**Inode (128 bytes):** type (free/file/dir, 2 B), link count (2 B), size (4 B), mtime (4 B),
12 direct block pointers, 1 single-indirect pointer (1,024 pointers). Max file = 12 + 1,024 = 1,036 blocks = 4,243,456 bytes.

**Directory:** a file whose contents are 32-byte entries: inode number (4 B) + name (28 B, NUL padded, so at most 27
characters). Entry with inode 0 = free slot. Direct blocks only (12 x 128 = 1,536 entries). No `.` / `..` entries
(the shell normalises them); the file system API takes absolute paths. Directories never shrink.
The link count of an inode is the number of directory entries that reference it (root = 1).

**Root** is inode 1. `/lost+found` is created by `mkfs`. First-fit allocation for inodes and blocks.

**Journal superblock:** magic, version, `log_blocks`, `last_ckpt_seq` (64-bit) = highest transaction that is completely finished.

**Transaction in the log:** `[DESC][image 1]...[image n][COMMIT]`, starting at log block 0.
* DESC: magic, `n`, `seq` (64-bit), then the n target block numbers (max 500).
* image i: the complete new content of target block i.
* COMMIT: magic, `n`, `seq`, **CRC-32 over DESC and all images**.
* `seq` of the next transaction = `last_ckpt_seq + 1`. A DESC whose seq is not `last_ckpt_seq + 1` is stale and ignored.
* At most `min(log_blocks - 2, 500)` = 61 metadata blocks per transaction with the default journal.

## 4. How an operation works

1. Take the global lock.
2. **Data first (ordered mode).** New file data is written straight to freshly allocated data blocks.
   Nothing points to these blocks yet, so a crash here is invisible (at worst some free blocks hold garbage).
   Replacing a file is **copy-on-write**: new blocks are allocated before the old ones are freed.
   Appending only touches the unused tail of the last block, which no reader can see.
3. **Build the transaction.** Every metadata block the operation changes (inode table blocks, bitmap blocks,
   directory blocks, the indirect block) is modified in a private copy (`txn_`, a map block -> content). No metadata
   reaches the disk yet. If anything fails (name exists, no space, ...) the copy is thrown away: the operation had no effect.
4. **Commit** (section 5) once, with all changed metadata blocks. 
5. Release the lock.

With the journal switched off (`mount -n`) step 4 just writes the same blocks to their real places in region order
(inode table, bitmaps, directory/indirect blocks) and issues one barrier. This is the baseline the tests compare with.

## 5. Commit protocol (journal on)

```
 1  write DESC and the n block images to the log                  crash point journal_after_desc
 2  BARRIER   (descriptor, images and the file data of step 2 above are durable)
                                                                  crash point journal_after_data
 3  write COMMIT (with CRC)
 4  BARRIER   ---- the transaction is now COMMITTED ----          crash point journal_after_commit
 5  checkpoint: write the n blocks to their real places
        inode table      ... crash point home_after_inodes
        bitmaps          ... crash point home_after_bitmaps
        directory/indirect blocks ... crash point home_after_dirs
 6  BARRIER
 7  write the journal superblock with last_ckpt_seq = seq        (transaction finished)
 8  BARRIER                                                       crash point journal_after_jsb
```

**Why the barriers are where they are.**
* Barrier 2 makes sure the images are durable *before* the commit record can be. Without it the disk may persist
  COMMIT first; after a crash COMMIT would describe images that are not there (the CRC catches most such
  cases, but data written in ordered mode could also still be missing).
* Barrier 4 makes the commit record durable before any real block is changed. From here on the new state is guaranteed.
* Barrier 6 makes the real blocks durable before the JSB says "finished"; otherwise a crash could leave a JSB claiming
  completion while the real blocks are old, and the journal would no longer be able to repair it.
* Barrier 8 makes "finished" durable (only an optimisation: if it is lost the replay is simply repeated).

The negative control (`mount --no-barriers`) demonstrates this: with the same random write-reordering it leaves damaged
file systems (script 11, 337 of 1,828 crashes in the sweep).

## 6. Recovery

At mount the superblock state flag says whether the last shutdown was clean (it is set dirty at mount and clean at
unmount). After an unclean shutdown, and with the journal on:

```
read the log block 0 (DESC)
if magic is wrong, or seq != last_ckpt_seq + 1, or n is out of range:  nothing pending
else compute the CRC over DESC + images, read COMMIT
     valid  (magic, n, seq, CRC, all targets inside the file system)  ->  REPLAY
     invalid                                                         ->  DISCARD
REPLAY :  write the images to their real places (same order as the checkpoint), barrier, JSB(last_ckpt_seq = seq), barrier
DISCARD:  JSB(last_ckpt_seq = seq), barrier      (so that the stale descriptor can never match again)
```

* **Replay is idempotent**: it writes whole blocks with fixed content. Power may fail during recovery any number
  of times; the next mount starts again and ends in the same state (tested: 3,002 scenarios, 1,211 with a third failure).
* A discarded transaction never touched its real blocks, so "discard" really means "the operation did not happen".
* Mounting a dirty image with the journal **off** abandons any pending transaction the same way (it is marked finished),
  so a later journaled mount cannot apply stale blocks on top of newer data.
* Recovery time depends only on the size of one transaction (at most 61 blocks), not on the size of the file system.

## 7. Why every operation is atomic (argument)

Let T be the transaction of an operation and C the moment the COMMIT block (with the barrier that follows) is durable.

* **Crash before C.** No real metadata block has been changed (they are written only after barrier 4), and the data blocks
  written in step 2 are not referenced by any committed metadata. Recovery finds no valid COMMIT (missing, stale seq,
  torn, or CRC mismatch) and discards T. The disk equals the state before the operation.
* **Crash after C.** The log holds the complete T. Real blocks are in any mixture of old and new, but recovery overwrites
  all of them with the images from the log. The disk equals the state after the operation.
* A torn or reordered write cannot create a valid-looking COMMIT: COMMIT is only valid if its sequence number is the
  expected one and its CRC matches DESC plus all n images exactly.
* Operations are serialised, so there is at most one transaction in flight.

The tests check this claim instead of trusting the argument (section 10).

## 8. fsck

`fsck` reads the raw image and shares no logic with `FileSystem` except the layout constants and the journal reader, so a
bug in the file system cannot hide from it. Passes: 0 superblock/journal/dirty flag; 1 every inode (type, size, pointers,
builds block -> owner); 2 walk the tree from the root (entries, names, references); 3 orphans; 4 link counts; 5 bitmaps.

Errors: `SB_BAD JSB_BAD ROOT_BAD INODE_BAD_TYPE INODE_BAD_PTR DIR_SIZE DIR_BAD_ENTRY DIR_DUP_NAME DIR_DANGLING DIR_MULTI_LINK
ORPHAN LINK_COUNT INODE_UNMARKED INODE_LEAK BLOCK_UNMARKED BLOCK_LEAK BLOCK_DUP`. Warnings: `DIRTY_FLAG`, `JOURNAL_PENDING`.
`clean` = no errors; `pristine` = no errors and no warnings.

Repair (`fsck -r`): truncate files at the first bad or duplicate pointer, drop bad directory entries, reconnect orphans to
`/lost+found/#<inode>` (empty orphans are freed; `/lost+found` is recreated if missing), correct link counts, rebuild both
bitmaps, abandon any pending journal transaction, mark the superblock clean, then check again. The tests demand a
pristine result after repair for every damaged image they produce (994 of 994).

## 9. Crash model of the test device

`BlockDevice` can stop the machine in four ways, all deterministic:

| Model | Meaning |
|---|---|
| `armAfterWrites(n)` | n more block writes complete, then power fails (the (n+1)-th never happens) |
| `armTornWrite(n, mask)` | the n-th write reaches the disk only in the 512-byte sectors selected by `mask`, then power fails |
| `armAtPoint(name, k)` | power fails the k-th time the file system reaches a named protocol point |
| `enableReorder(seed, keep)` | writes stay in a volatile cache until `flush()` (a barrier); at power failure a random (or all / none) subset of the writes since the last barrier survives |

Assumptions: a completed barrier makes all earlier writes durable; a sector is either fully written or not; the
only reordering is between barriers. Not modelled: bit rot, misdirected writes, lying disks, a sector torn *inside* itself.

## 10. How it is tested (see `tools/`)

* **Sweeps** (`sweep.cpp`): for each operation of three workloads the power is cut at every block write
  (before it, torn in 7 sector patterns, at each of 7 named points, and after random cache reordering with several seeds).
  After each crash the image is mounted (recovery), compared with the file system tree before and after the operation, checked
  with fsck, and the outcome must be exactly "before" or "after" and pristine. The outcome must flip from before to after
  exactly once along the write sequence. Operations that fail (disk full) must leave the state unchanged.
* **Negative controls**: the same sweeps without the journal, and with the journal but without barriers, must show damage
  (otherwise the harness would prove nothing). With damage, `fsck -r` must make the image pristine.
* **Recovery sweeps**: after each first crash, a second failure is injected at every write/point of the recovery, and a third one
  inside the second recovery.
* **Fuzz** (`fuzz.cpp`): random operations compared with an in-memory model (`model.h`), with random power failures.
* **Stress** (`stress.cpp`): several threads, each with its own subtree and a shared directory, compared with per-thread models.
* **Unit tests, scripts, benchmarks**: `tests/unit_tests.cpp`, `tests/scripts/*.jfs`, `bench.cpp`.
* Sanitizers: AddressSanitizer + UndefinedBehaviorSanitizer (everything), ThreadSanitizer (stress), valgrind (unit tests, CLI).

## 11. Known limitations

See README section 7. In short: copy-on-write rewrites need free space; directories never shrink and hold at most 1,536 entries;
one global lock; metadata-only journaling; the failure model is an assumption (section 9).
