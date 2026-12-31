# Working on JournalFS

This page describes how the group changes the code: branches, commit messages, reviews, tests
and releases. The rules are short on purpose, because the group has three members.

## Who looks after what

The areas follow the approved proposal. The owner of an area is the natural reviewer of any change in it.

| Area | Files | Owner |
|---|---|---|
| Journal, commit protocol, recovery, fsck | `src/journal.*`, `src/fsck.*` | Abdullah Irfan |
| Block layer, inodes, bitmaps, directories, file operations | `src/layout.*`, `src/fs_core.cpp`, `src/fs_ops.cpp` | Danish Tariq |
| Shell, crash injector, test harness | `src/shell.*`, `src/device.*`, `src/main.cpp`, `tools/`, `tests/` | Ahmed Abrar Majeed |

## Branches

* `main` always builds and passes `make check-quick`. Nobody pushes to it directly; changes arrive
  through pull requests.
* Work happens on short-lived branches with one topic each:
  `feature/<area>-<name>`, `fix/<area>-<name>`, `test/<name>`, `docs/<name>`
  (areas: `journal`, `fs`, `fsck`, `shell`, `device`, `tools`). Example: `fix/fsck-first-bad-pointer`.
* Pull requests are merged with a merge commit (no fast-forward), so the branch stays visible in
  `git log --graph`. Delete the branch after the merge.

## Commits

One logical change per commit. The first line is `<area>: <what, in the imperative>` and at most
72 characters; the body says *why*, not what the diff already shows.

```
journal: discard advances the journal superblock

A discarded transaction kept its sequence number as "next", so fsck kept
reporting JOURNAL_PENDING. Advance last_ckpt_seq when a transaction is
discarded and add a unit test.
```

Do not commit disk images (`*.img`), build output (`build/`) or the generated `.exe` files; `.gitignore`
already excludes them.

## Pull requests and review

1. Open the pull request from your branch; fill in the template (what, why, checklist).
2. The three CI jobs must be green: `make check-quick`, the CMake build with `ctest`, and the
   sanitizer build (`make asan`).
3. At least one other member reviews it. For a change in someone else's area, that owner reviews.
4. The author merges after the approval.

## What has to be tested

* A new behaviour gets a unit test (`tests/unit_tests.cpp`) or a scenario script (`tests/scripts/*.jfs`).
* A bug fix gets a test that fails without the fix. (Section 6.8 of the report lists the defects that
  the experiments exposed during development.)
* A change to the commit protocol, recovery or the on-disk format must keep the **full** suite green:
  `make check`. The journaled configuration has to stay at "every crash consistent and atomic"
  (5,757 of 5,757 simulated crashes in the reported run) and the no-journal and barriers-off runs have
  to keep failing, which shows that the tests still detect errors.
* Update `docs/DESIGN.md` when the on-disk format or the protocol changes.

## Releases

Versions are tags of the form `vMAJOR.MINOR.PATCH`. `v1.0.0` is the version submitted for the
course. Every release gets an entry in `CHANGELOG.md`. The prebuilt Windows programs are attached to
the release instead of being committed.

## History of this repository

The code base was put under version control on 2026-12-31 as a series of layered commits (layout,
device, journal and file-system interface, file operations, fsck, shell, tests, tools, documents,
results). Development before that date was not tracked in Git, and the history does not pretend
otherwise.
