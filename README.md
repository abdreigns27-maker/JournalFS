# JournalFS - a crash-consistent journaling file system in C++

JournalFS is a small, complete file system that lives inside a disk-image file
(or in memory). It has inodes, bitmaps, directories, files up to ~4 MB, a
**write-ahead journal** with checksummed transactions, **crash recovery**, an
independent **fsck** checker/repairer, an interactive **shell**, a **script
language** for repeatable crash experiments, and a test/benchmark harness that
cuts the power at *every possible moment* and checks the result.

Course: Operating Systems Lab project (BNU, Fall 2026) - group of three:
Abdullah Irfan (F2024-0146), Danish Tariq (F2024-0017), Ahmed Abrar Majeed (F2024-0262).

```
 shell / scripts ──►  FileSystem  ──►  journal  ──►  BlockDevice (disk image + crash injector)
 (journalfs)          paths, inodes,     commit,        the only code that touches the file;
                      directories,       checkpoint,    can lose power after N writes, tear a
                      file data          replay         write, or reorder cached writes
                              fsck (separate checker: reads the raw disk, trusts nothing)
```

## 1. Build

| Platform | Command |
|---|---|
| Linux / macOS / WSL | `make` (needs g++ or clang++ with C++17) |
| any, with CMake | `cmake -S . -B build && cmake --build build` |
| Windows (MSYS2/MinGW-w64 g++ with POSIX threads) | `build_windows.bat` |
| Windows, no compiler | use the ready-made executables in `windows\` (see `windows\README.txt`) |

Results: `journalfs` (the program), `jfs_tools` (test + benchmark harness), `jfs_unit` (unit tests).

## 2. See it work (2 minutes)

```
make demo                 # the same power failure with and without the journal
build/journalfs shell disk.img    # after:  build/journalfs mkfs disk.img --size-mb 16
```

Inside the shell:

```
jfs:/> mkdir /docs
jfs:/> write /docs/a.txt first file
jfs:/> crash at journal_after_commit        # power will fail right after the commit record
jfs:/> write /docs/b.txt second file
*** POWER LOSS: power lost at crash point 'journal_after_commit'
jfs:/> mount
  previous shutdown: NOT CLEAN (crash detected)
  recovery: transaction #3 was committed: replayed 4 blocks
jfs:/> cat /docs/b.txt
second file
```

`docs/DEMO_GUIDE.md` is a step-by-step presentation script.

## 3. Command line

```
journalfs mkfs  <image> [--size-mb N | --blocks N] [--inodes N] [--journal-blocks N]
journalfs shell <image> [--no-journal] [--no-barriers]
journalfs run   <script.jfs> [--image FILE | --blocks N] [--mode journal|nojournal|both] [--quiet]
journalfs fsck  <image> [-r]          # -r repairs
journalfs info  <image>               # layout, state, journal status
```

Shell commands (type `help`): `ls tree mkdir rmdir touch write append cat rm mv stat cd pwd put get
genfile genappend hash df info stats journal jdump trace hexdump mkfs mount umount mode fsck crash
poweroff snapshot restore run expect repeat echo exit`.

Crash injection (`crash ...`):

| Command | Meaning |
|---|---|
| `crash after N` | power fails once N more block writes have completed |
| `crash torn N [11110000]` | the N-th write only reaches the disk in some 512-byte sectors, then power fails |
| `crash at POINT [k]` | power fails at a named point of the commit/checkpoint protocol (`journal_after_desc`, `journal_after_data`, `journal_after_commit`, `journal_after_jsb`, `home_after_inodes`, `home_after_bitmaps`, `home_after_dirs`) |
| `crash reorder [seed] [all\|none\|random]` | writes sit in a volatile cache until a barrier; a power failure keeps a random subset |
| `crash now` / `poweroff` | immediate power failure |

A crash armed while the power is off stays armed for the next boot, so it can hit the *recovery*.

Scripts (`tests/scripts/*.jfs`) are lists of shell commands with `expect ...` checks, e.g.
`expect recovery replayed`, `expect fsck pristine`, `expect content /docs/b.txt second file`.
Lines starting with `[journal]` or `[nojournal]` run only in that mode.

## 4. Tests

```
make test          # 76 unit tests + 16 scripts, ~5 s
make check         # everything below, ~30 s, writes results/*.csv and results/full_test_log.txt
make asan          # the same under AddressSanitizer + UBSan
make tsan          # multi-threaded stress under ThreadSanitizer
make charts        # charts/*.png from results/*.csv
```

What `make check` does and what it found (full run, results are in `results/`):

| Stage | What it does | Result |
|---|---|---|
| Unit tests | 76 tests, 588 checks (layout, device, journal, every file operation, fsck codes, shell) | 0 failed |
| Scripts | 16 crash/recovery demos with self-checking expectations, run in both modes | all pass |
| Crash sweeps | for 3 workloads (41 operations) cut the power at every block write (before it, torn at 7 sector patterns, at 7 named protocol points, and with 4 random cache-reordering seeds per write) | **journal: 5,757 crashes, every one recovered to exactly the old or the new state with a pristine fsck**; no journal: 2,601 crashes, 994 left an inconsistent file system |
| Negative control | the journal with write barriers disabled | 337 of 1,828 reorder crashes inconsistent - the barriers are needed |
| Crash during recovery | a second failure at every write/point of the recovery, and a third one inside that | 3,002 scenarios (1,211 with a third failure) all recovered |
| Fuzzing | 40 seeds x 700 random operations compared with an in-memory model, with random power failures | 971 power failures, 0 mismatches |
| Stress | 4-8 threads doing random operations on one file system | model and fsck agree; clean under ThreadSanitizer |
| Benchmarks | cost of each operation; recovery time vs. file system size | see `charts/` |

## 5. Design in one page

* **Disk layout** (4 KB blocks): `superblock | journal (JSB + 63 log blocks) | inode bitmap | block bitmap | inode table | data`.
* **Inodes** are 128 bytes: 12 direct pointers + 1 single-indirect (max file 1,036 blocks = 4.04 MB).
  **Directories** are files of 32-byte entries (inode number + 27-char name).
* **Metadata journaling, ordered mode.** File data is written to its final (new) blocks first. All
  metadata an operation changes (inode table, bitmaps, directory and indirect blocks) is collected in
  one transaction and committed once. A failed operation discards the transaction (atomic).
* **Journal transaction** = `descriptor | block images | commit record`. The commit record carries a
  CRC-32 over the descriptor and all images, so a torn or incomplete transaction is detected.
* **Commit protocol** (4 write barriers): descriptor + images, barrier, commit record, barrier,
  checkpoint (write the blocks to their real places), barrier, journal superblock (`last_ckpt_seq`), barrier.
* **Recovery** (at mount after an unclean shutdown): if the pending transaction has a valid commit
  record it is replayed (idempotent, so a crash during recovery is harmless); otherwise it is discarded.
* **fsck** re-derives everything from the raw disk (inode table walk, directory tree walk, bitmap
  comparison) and reports 17 error classes; `-r` repairs them (orphans go to `/lost+found`).
* **Concurrency:** one global lock around each operation.

Full details: `docs/DESIGN.md`.

## 6. Project layout

```
src/        layout.* (on-disk formats)   device.* (block device + crash injector)
            journal.* (commit/replay)    fs.h fs_core.cpp fs_ops.cpp (file system)
            fsck.*                       shell.* main.cpp (CLI, script language)
tools/      jfs_tools: crash sweeps, fuzzer, stress test, benchmarks; make_charts.py
tests/      unit_tests.cpp, scripts/*.jfs (demo + regression scripts)
docs/       DESIGN.md, DEMO_GUIDE.md, VIVA_GUIDE.md
results/    CSV files and log of the last full test run;   charts/  the figures
.github/    CI workflows (build, tests, sanitizers), pull-request and issue templates
CONTRIBUTING.md  branches, commits, reviews, tests, releases     CHANGELOG.md  release notes
```

### Repository and workflow

The code lives in Git (`main` plus short-lived topic branches). Every change goes through a pull
request that needs a green CI run and a review by another member; releases are tags (`v1.0.0` is the
submitted version). The CI runs three jobs on every push and pull request: `make check-quick`, the
CMake build with `ctest`, and the AddressSanitizer/UBSan build. Details, branch names and commit
message format are in `CONTRIBUTING.md`; the changes per version are in `CHANGELOG.md`.

## 7. Limitations and assumptions (please read)

* The crash model assumes writes are durable once a barrier returns, that a torn block write loses
  whole 512-byte sectors (any subset), and that the volatile cache may reorder writes between barriers.
  It does not model bit rot, misdirected writes or a disk that lies about barriers.
* Benchmarks run on a disk image in a normal file or in memory without `fsync` on the host, so
  absolute times say nothing about real disks; the block-write and barrier counts are the meaningful numbers.
* Rewriting a file is copy-on-write: replacing a big file needs free space for the new copy.
* Directories never shrink and hold at most 1,536 entries (12 direct blocks); no `.`/`..` entries
  (the shell resolves them); one journal transaction holds at most 61 metadata blocks.
* A single global lock serialises operations (correct, not scalable). No permissions, no timestamps
  beyond mtime, no hard links or symlinks.
* Only metadata is journaled (like ext3 `data=ordered`): file *contents* of an interrupted overwrite are
  either entirely the old or entirely the new file because rewrites are copy-on-write, but there is no
  data journaling mode.
* Windows executables were cross-compiled with MinGW-w64; see `windows\README.txt` for what was and was not run.
