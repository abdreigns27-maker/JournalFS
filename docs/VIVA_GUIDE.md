# Viva guide: understand it, explain it, defend it

Read `docs/DESIGN.md` once, then use this file. Read the code in the order of section 2 while the program is
running next to you; every function named here is short enough to read in a minute.

## 1. The project in five sentences

1. A file system keeps several related structures (directory entry, inode, bitmaps). One operation, for example creating a
   file, must change several of them, but a disk can only write one block at a time, so a power failure in the middle
   leaves them inconsistent.
2. A **journal** fixes this: before changing anything in place the file system writes the complete set of changes to a log and
   marks it with a commit record.
3. If power fails before the commit record is on disk, the operation is thrown away; if it fails after it, recovery redoes the
   operation from the log. Either way the operation is **all or nothing**.
4. We built the file system, the journal, recovery, a checker (fsck) and a crash simulator, and tested by cutting the power
   at every possible moment of every operation.
5. Result: with the journal every one of about 5,800 crashes ended in exactly the old or the new state; without it 994 of 2,601 crashes left damage.

## 2. Code tour (read in this order)

| File | What to look at |
|---|---|
| `src/layout.h/.cpp` | constants (block size, inode size, pointers), hand-written little-endian encode/decode, CRC-32, `Superblock`, `Inode`, `JournalSB` |
| `src/device.h/.cpp` | `BlockDevice::read/write/flush`; the crash plan (`armAfterWrites`, `armTornWrite`, `armAtPoint`), `enableReorder`, `finalizeCrash` (what survives a power failure) |
| `src/fs_core.cpp` | `mkfs`, `mount` (sets dirty flag, runs recovery), `unmount`, the transaction buffer `viewBlk/mod/putBlk/commitTxn`, `allocInode`, `allocDataBlocks`, path lookup |
| `src/fs_ops.cpp` | directory helpers (`dirAdd`, `dirRemove`, `dirFind`), then `mkdir`, `writeFileLocked` (copy-on-write), `appendFile`, `removeFile`, `rename` |
| `src/journal.cpp` | **the heart**: `readPendingTxn`, `journalCommit` (the 8 steps), `homeWrite`, `directCommit` (no-journal baseline), `recover` |
| `src/fsck.cpp` | passes 0-5 and the repair (`finishRepair`) |
| `src/shell.cpp`, `main.cpp` | command table, `doCrash`, `doExpect`, script runner |
| `tools/sweep.cpp` | `runOne` (one crash scenario), the loops over models, the checks |
| `tools/model.h`, `fuzz.cpp`, `stress.cpp` | in-memory reference model; random operations; threads |

Suggested split for explaining (the proposal's roles): Abdullah - `journal.cpp`, recovery, `fsck.cpp`; Danish - `layout`, block allocation,
inodes, directories, file operations (`fs_core.cpp`, `fs_ops.cpp`); Ahmed - shell, crash injector (`device.cpp`), harness (`tools/`).
Whoever explains a part should be able to run its tests: `build/jfs_unit <part of a test name>` runs a subset (`--list` shows names).

## 3. Questions and answers

**What problem does a journal solve?**
Crash consistency. An operation like "create a file" touches the inode bitmap, the inode table, a data block, the block bitmap and a
directory block. A power failure between those writes leaves, for example, an inode that no directory entry points to. Without a
journal the only cure is fsck, which scans the whole disk after every crash.

**Why not just write the blocks in a careful order?**
Careful ordering (as in soft updates) removes some inconsistencies but not all, still leaves leaked blocks and inodes that need an fsck, and
is hard to get right for operations such as rename. Our no-journal baseline writes in a fixed order and still has 994 damaged outcomes out of 2,601 crashes.

**Walk me through a journaled write.**
Data blocks are written first to new places. Then the changed metadata blocks (inode, bitmaps, directory) are copied into the log with a
descriptor; barrier; commit record with a CRC; barrier. Now the operation is committed. Then the blocks are written to their real places
(checkpoint); barrier; the journal superblock is updated to say the transaction is finished; barrier. (`journalCommit`.)

**What is the commit point?**
The moment the commit record is durable (after barrier 4). Before it the operation never happened, after it the operation is guaranteed.
Figure 1 in the report shows the outcome flipping from "old" to "new" exactly at that write.

**What does recovery do?**
At mount after an unclean shutdown it reads the descriptor of the pending transaction (sequence number = last finished + 1). If a valid
commit record with a matching CRC follows, it replays the blocks to their real places; otherwise it discards the transaction. (`recover`.)

**Why is a CRC needed if there is a commit record?**
The disk can persist writes in any order between barriers and a power failure can tear a write. The commit record is only trusted if its sequence
number is the expected one and the CRC over the descriptor and all images matches; so a half-written transaction is never replayed.

**What if the commit record itself is torn?**
The fields live in the first sector. If that sector reached the disk the commit is complete and valid; if not, the block holds an old commit record with an
old sequence number and is rejected. We tested all sector patterns for every write (`crash torn N 01010101` in the shell).

**Why is replay safe to repeat?**
It writes whole blocks with fixed content, so applying it twice gives the same result as once. That is why a power failure during recovery is harmless
(tested with failures at every write of the recovery and a third failure inside the next one).

**Why do you need barriers? Show me.**
Without them the disk may complete the commit record before the images, or the journal superblock before the real blocks. Script 11 runs the
same crash with barriers (pristine) and without (fsck finds orphans). In the sweep the barrier-less journal produced 337 inconsistent states out of 1,828.

**What is ordered mode? Why write the data first?**
Only metadata goes through the journal (like ext3 `data=ordered`). The file data is written to new blocks before the commit, so after the commit every pointer
points to data that is already on disk. If the order were reversed a crash could leave a file whose pointers lead to blocks that still hold somebody
else's old data (an information leak) or garbage.

**What happens to the data of a file being overwritten when power fails?**
Rewrites are copy-on-write: new blocks are allocated and written, then the metadata that switches the file to them is committed. After a crash you see the
whole old file or the whole new file, never a mixture. The price: you need free space for the new copy (script 04 shows the failure at a full disk).

**Why not journal the data as well?**
It doubles the data writes. It would protect overwrites in place, but copy-on-write already gives us the same guarantee for contents. Data journaling is listed as
future work.

**How is this different from ext3 / ext4?**
Same idea (JBD/JBD2: descriptor blocks, commit blocks, checksums, ordered mode). ext4 batches many operations into one transaction and commits
periodically, supports multiple outstanding transactions and has a circular log; we commit one transaction per operation and have one transaction in flight,
which is simpler but costs more barriers per operation (figure 3).

**Why does the journaled version write more blocks?**
Every metadata block is written twice (log and real place) plus descriptor, commit record and journal superblock: 11 versus 4 block writes for creating an empty file.
The benefit is recovery in constant time and no possibility of inconsistency.

**How fast is recovery compared with fsck?**
Journal replay re-applies one transaction (about 7 block writes) whatever the size of the disk; fsck must read all inodes and bitmaps, so it grows with the size
(figure 4: 0.06 ms against 7.4 ms for fsck and 16.4 ms with repair on a 256 MB image, in memory).

**What does fsck check?**
Superblock and journal, every inode's type, size and pointers, the directory tree from the root, orphans, link counts, and both bitmaps against what is really used
(17 error classes). It is independent of the file system code, so a bug in the file system cannot hide from it.

**How do you know the tests are meaningful?**
They have negative controls: the same harness without the journal and with the journal but no barriers must show damage, and `fsck -r` must repair it. If the harness
could not detect damage, those runs would be clean as well.

**What does "torn write" mean here?**
A block write interrupted so that only some of its 512-byte sectors reach the disk. We try seven patterns (first half, second half, alternate sectors, all but one, only one...).

**What crash model do you assume? What is not covered?**
Barriers work, sectors are written completely or not at all, reordering happens only between barriers. Not covered: a disk that lies about barriers, bit rot, misdirected writes, a
sector torn inside itself. Real hardware testing (pulling a plug) was not done.

**What are the limits of your file system?**
File size 4 MB (12 direct + one indirect block), 27-character names, directories up to 1,536 entries and they never shrink, a journal transaction up to 61 metadata blocks, one
global lock. Rewriting needs free space.

**What happens if one operation needs more metadata blocks than the journal holds?**
It fails cleanly before writing anything ("operation changes N metadata blocks but the journal holds at most 61"). Operations in this file system touch at most a handful of metadata blocks
(a remove of a 4 MB file touches the inode, directory and a few bitmap blocks).

**Is it thread-safe?**
Yes, by one global mutex around each public operation. The stress test runs 4-8 threads against a model and also passes ThreadSanitizer. It is not scalable.

**How does `rename` stay atomic?**
It changes two directory entries (and possibly two directory blocks) inside one transaction: both changes commit together or not at all. Without the journal a crash between
the two writes can lose the file (script 13, case 3).

**What is the `lost+found` directory?**
Where fsck reconnects files that exist but that no directory refers to. Files are named by inode number (`#5`).

**What is the sequence number for?**
It ties a descriptor and its commit record together and makes old log content harmless: after a transaction is finished `last_ckpt_seq` is increased, so a stale descriptor in the
log no longer matches "last finished + 1" and cannot be replayed again.

**What did you find while testing?**
(Be honest and specific.) The tests found real bugs during development: a discarded transaction left a stale descriptor that fsck reported as pending; the block count of an inode with
a corrupt size near 2^32 overflowed; fsck repair reported blocks it had allocated itself as unmarked; and the repair kept the first rather than the earliest bad pointer. All were fixed, and the test suite that exposed them
runs on every change (CI).

**What would you do next?**
Data journaling mode, batching several operations per transaction (group commit), a circular log with several transactions, double-indirect blocks for larger files, directory shrinking,
fine-grained locking, and testing on a real device with power cuts.

## 4. Process, version control and the proposal

**Which software engineering model did you use, and why?**
An incremental, test-driven model inside a plan-driven frame. The plan came first: the approved proposal fixed scope, modules and interfaces, and `docs/DESIGN.md` is the written specification.
Then the system was built in increments, each depending only on the ones before it (layout, block device and crash simulator, journal, file operations, fsck, shell, harness), and an increment
counted as finished only when its tests passed. Pure waterfall did not fit, because crash behaviour cannot be fully specified in advance: the experiments exposed defects (six are listed in
report section 6.8) and we had to go back and fix them. Scrum was too heavy for a group of three with a fixed, approved scope and no product owner.

**What were the increments and how was each one checked?**
Report section 8.3 has the table: for each increment the source files and the tests that had to pass (for example the journal: commit, replay, discard, corrupted records, wrong sequence
numbers; the harness: every crash consistent for the journal and failing as expected for no-journal and barriers-off).

**How do you use Git and GitHub?**
`main` always builds and passes `make check-quick`. Changes go on short-lived topic branches (`feature/journal-...`, `fix/fsck-...`), are merged by pull request after a review by another member and a
green CI run (three jobs: make, CMake + ctest, sanitizers). Releases are tags; `v1.0.0` is the submitted version; `CHANGELOG.md` lists what is in it. Everything is written down in `CONTRIBUTING.md`.
Show it: `git log --oneline --graph --decorate`, `git tag`, the Actions tab.

**Honest answer about the history.**
The code was put under version control on 2026-12-31 as layered commits; before that it was not in Git, so the history is short and starts on that date. Do not claim otherwise.

**How does the result compare with the proposal?**
Report chapter 9 maps every commitment of the proposal to the evidence. Everything promised was delivered, including both stretch goals (indirect blocks, randomised crash points). The differences:
the measured tests ran on Linux with g++ and clang++ instead of Windows 11; the Windows programs are cross-compiled with MinGW-w64 and have not been run by us; MSVC was not tried.

**What risks from the proposal happened?**
Report section 8.6 lists the four risks of the proposal with the outcome of each. The one that mattered most was the size of the job; it was handled as planned by keeping to one single-transaction journal,
direct and one indirect block per inode, and simulated crashes.

## 5. Things you should be able to do on demand

* Build and run: `make && make test`, then `make check`.
* Reproduce a damaged file system without the journal and repair it (demo guide section 2).
* Show the commit point: script 16 (`journalfs run tests/scripts/16_snapshot_and_replay.jfs --mode journal`).
* Show `jdump` between a crash and the next mount.
* Say honestly what is simplified: single global lock, no data journaling, simulated failures only.
* Show the repository: `git log --oneline --graph --decorate`, `git tag`, and `CONTRIBUTING.md`.
