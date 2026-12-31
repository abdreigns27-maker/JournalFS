@echo off
rem ---------------------------------------------------------------------------
rem  Builds JournalFS on Windows with MinGW-w64 g++ (for example from MSYS2:
rem  open the "MSYS2 UCRT64" shell once and run:  pacman -S mingw-w64-ucrt-x86_64-gcc
rem  then add C:\msys64\ucrt64\bin to PATH).  The g++ must use POSIX threads
rem  (the MSYS2 ones do; the "win32 threads" flavour has no std::mutex).
rem  Result: build\journalfs.exe  build\jfs_tools.exe  build\jfs_unit.exe
rem ---------------------------------------------------------------------------
setlocal
where g++ >nul 2>nul
if errorlevel 1 (
  echo g++ was not found. Install MSYS2 + mingw-w64 gcc and put its bin folder on PATH.
  exit /b 1
)
if not exist build mkdir build

set LIB=src\layout.cpp src\device.cpp src\fs_core.cpp src\fs_ops.cpp src\journal.cpp src\fsck.cpp src\shell.cpp
set TOOLS=tools\jfs_tools.cpp tools\workload.cpp tools\sweep.cpp tools\fuzz.cpp tools\stress.cpp tools\bench.cpp
set FLAGS=-std=c++17 -O2 -Wall -Wextra -static -Isrc -Itools

echo Building journalfs.exe ...
g++ %FLAGS% src\main.cpp %LIB% -o build\journalfs.exe || exit /b 1
echo Building jfs_tools.exe ...
g++ %FLAGS% %TOOLS% %LIB% -o build\jfs_tools.exe || exit /b 1
echo Building jfs_unit.exe ...
g++ %FLAGS% tests\unit_tests.cpp %LIB% -o build\jfs_unit.exe || exit /b 1

echo.
echo Done. Try:
echo    build\jfs_unit.exe
echo    build\journalfs.exe run tests\scripts\12_same_crash_with_and_without_journal.jfs --mode both
echo    build\jfs_tools.exe all --quick --out results --scripts tests\scripts
endlocal
