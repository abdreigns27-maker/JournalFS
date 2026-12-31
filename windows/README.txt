JournalFS - ready-made Windows programs (64-bit, no installation needed)
=======================================================================

journalfs.exe   the file system program   (mkfs / shell / run / fsck / info)
jfs_tools.exe   test and benchmark harness (scripts, crash sweeps, fuzz, stress, bench)
jfs_unit.exe    unit tests

How these were made: cross-compiled on Linux with MinGW-w64 (g++ 13, POSIX threads, static
linking, -std=c++17 -Wall -Wextra: no warnings).  The same source was built and tested on Linux with
g++ and clang++, AddressSanitizer, UndefinedBehaviorSanitizer, ThreadSanitizer and valgrind.

IMPORTANT - what was NOT checked: the Windows executables themselves could not be run in the
environment where they were built (no Windows machine, and Wine did not start there).  So please
run these three commands on your Windows PC before relying on them; each must end with
"0 failed" / "PASS":

    windows\jfs_unit.exe
    windows\journalfs.exe run tests\scripts\12_same_crash_with_and_without_journal.jfs --mode both
    windows\jfs_tools.exe all --quick --out results --scripts tests\scripts

If anything fails, or Windows SmartScreen / antivirus blocks an unsigned program, rebuild from
source with build_windows.bat (needs MSYS2 + mingw-w64 g++), or use WSL and "make".

Use them from the project folder (the one that contains the tests\ folder), in a normal
Command Prompt or PowerShell:

    windows\journalfs.exe mkfs demo.img --size-mb 16
    windows\journalfs.exe shell demo.img
