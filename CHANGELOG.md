# Changelog

All notable changes to JournalFS. Versions are tags of this repository.

## [1.0.0] - 2026-12-31

First complete version, submitted for the Operating Systems Lab.

### Added
- Inode-based file system on a disk-image file or in memory: 4 KB blocks, inode and block bitmaps,
  12 direct and one indirect pointer per inode (files up to about 4 MB), directories with
  27-character names, path resolution.
- Operations: create, read, write, append, delete, mkdir, rmdir, rename, ls, stat.
- Metadata write-ahead journal in ordered mode: descriptor, block images and a commit record
  protected by CRC-32; commit protocol with four write barriers; checkpoint; replay at mount after an
  unclean shutdown; discard of incomplete transactions.
- Journal-off mode as the baseline for comparison, and a barriers-off mode as a negative control.
- Independent fsck with 17 error classes and a repair mode (`-r`).
- Block-device crash simulator: cut before write k, torn writes, named points of the commit protocol,
  reordered cache, and a failure during recovery.
- Interactive shell and a script language with built-in expectations; 16 scenario scripts.
- Test harness `jfs_tools`: exhaustive crash sweeps, crash-during-recovery sweep, model-based fuzzer,
  multi-threaded stress test, benchmarks. 76 unit tests with 588 checks.
- Build files for make, CMake and Windows (MinGW-w64); GitHub Actions workflow.
- Documents: `README.md`, `docs/DESIGN.md`, `docs/DEMO_GUIDE.md`, `docs/VIVA_GUIDE.md`; result tables
  and charts of the full test run in `results/` and `charts/`.

### Known limits
See the "Limitations" section of `README.md` and Section 7.2 of the report.
