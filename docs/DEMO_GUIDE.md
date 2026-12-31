# Live demo guide (about 10 minutes)

Everything below was run exactly like this; the output shown is what you should see. Inode numbers and
block numbers in the output depend on the order of commands, so keep to the order given.

## 0. Preparation (before the viva)

```
make                                        # or build_windows.bat, or use windows\journalfs.exe
build/journalfs mkfs demo.img --size-mb 16
```

Have two terminals ready: one for the shell, one for `jfs_tools`. Keep `charts/fig1_crash_timeline.png` open.

## 1. Basic operations (1 minute)

```
build/journalfs shell demo.img
jfs:/> mkdir /docs
jfs:/> write /docs/notes.txt lecture notes
jfs:/> tree
jfs:/> df
jfs:/> info                      # shows superblock, journal, regions
```

Say: it is a real file system on a disk-image file: superblock, journal, bitmaps, inode table, data; files up to about 4 MB.

## 2. Without a journal: one power failure damages the file system (2 minutes)

```
jfs:/> umount
jfs:/> mode nojournal
jfs:/> mount
jfs:/> crash after 4                   # the power will fail after 4 more block writes
jfs:/> write /docs/report.txt my report
*** POWER LOSS: power lost after 4 block writes (the next write ... never happened)
jfs:/> mount
  previous shutdown: NOT CLEAN (crash detected)
  recovery: journal off: journal was empty
jfs:/> umount
jfs:/> fsck
ERROR   [ORPHAN] inode 5 (file, 9 bytes) is not referenced by any directory
fsck: file system is INCONSISTENT: 1 error(s), 0 warning(s)
jfs:/> fsck -r                          # repair
... reconnected as /lost+found/#5  -> fixed
fsck: re-check: file system is CLEAN
```

Say: creating a file needs 5 block writes (data, inode, two bitmaps, directory). The power failed before the directory
entry: the file exists but nobody points to it. `fsck` found it by scanning the whole disk; the repair put it in `/lost+found`.
Show `ls /lost+found` and `cat /lost+found/#5` after `mode journal` + `mount`.

## 3. With the journal: the same failure, no damage (3 minutes)

Use a fresh image (`exit`, then `journalfs mkfs demo2.img --size-mb 16`, `journalfs shell demo2.img`).

```
jfs:/> mkdir /docs
jfs:/> write /docs/notes.txt lecture notes
jfs:/> crash at journal_after_data       # power fails BEFORE the commit record is written
jfs:/> write /docs/report.txt my report
*** POWER LOSS: power lost at crash point 'journal_after_data'
jfs:/> mount
  recovery: transaction #3 has no valid commit record: discarded
jfs:/> ls /docs                          # only notes.txt: the operation did not happen at all
```

```
jfs:/> crash at journal_after_commit     # power fails right AFTER the commit record is durable
jfs:/> write /docs/report.txt my report
jfs:/> jdump                             # the disk now holds a COMMITTED transaction that was never applied
pending transaction: #4, 4 blocks (COMMITTED - recovery will replay it)
jfs:/> mount
  recovery: transaction #4 was committed: replayed 4 blocks
jfs:/> cat /docs/report.txt
my report
```

Say: the commit record is the decision point. Before it: old state. After it: new state, even though the real blocks were
never written - recovery finishes the job from the journal. No scan of the disk is needed.

## 4. Power fails again during recovery (1 minute)

```
jfs:/> crash at journal_after_commit
jfs:/> write /docs/second.txt second
jfs:/> crash at home_after_bitmaps       # armed while the power is off: it hits the recovery
jfs:/> mount
*** POWER LOSS: power lost at crash point 'home_after_bitmaps'
jfs:/> crash off
jfs:/> mount
  recovery: transaction #5 was committed: replayed 4 blocks
jfs:/> ls /docs                          # notes.txt, report.txt, second.txt
jfs:/> umount
jfs:/> fsck
fsck: file system is CLEAN
```

Say: replay writes whole blocks with fixed content, so it can be repeated; being interrupted costs nothing.

## 5. Why barriers matter (1 minute)

Run the script and read the two halves of its output:

```
build/journalfs run tests/scripts/11_write_barriers_matter.jfs --mode journal
```

Say: a disk may reorder cached writes. Same crash, same seed: with barriers the file system is pristine; without them
`fsck` reports ORPHAN / INODE_UNMARKED / BLOCK_UNMARKED.

## 6. The evidence: crash at every possible moment (2 minutes)

```
build/jfs_tools sweep --quick --out results_demo        # about 5 seconds
```

Open `charts/fig2_crash_outcomes.png` and `charts/fig1_crash_timeline.png`. Say: for each operation the harness cuts
the power before every block write, tears writes, stops at named protocol points and reorders cached writes, then mounts, runs recovery
and `fsck` and compares with the file system before and after the operation. With the journal: 5,757 crashes (full run), all of them
ended in exactly the old or exactly the new state and a pristine fsck. Without the journal 994 of 2,601 were inconsistent.

Finish with `charts/fig4_recovery_time.png`: journal replay takes the same time for any file system size (it only re-applies one
transaction), `fsck` grows with the size of the disk.

## 7. The repository (30 seconds, only if asked)

```
git log --oneline --graph --decorate        # layered history, merge of the CI branch, tag v1.0.0
git tag                                     # v1.0.0
```

Say: `main` always builds and passes `make check-quick`; changes go through branches and reviewed pull requests; CI runs three jobs
(`make`, CMake with `ctest`, sanitizers). The rules are in `CONTRIBUTING.md`. The history starts on 2026-12-31, when the code was put under Git.

## If something goes wrong during the demo

* Wrong inode number in `cat /lost+found/#5`: use `ls /lost+found` and the name it shows.
* Shell says "the file system is mounted": type `umount` first (fsck and mkfs need an unmounted disk).
* Start over: `exit`, delete the `.img` file, run `mkfs` again. `restore`/`snapshot` inside the shell also give you a quick reset.
* No time for the live shell: `build/journalfs run tests/scripts/06_crash_after_commit.jfs --mode journal` shows the whole story.
