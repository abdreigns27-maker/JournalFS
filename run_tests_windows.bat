@echo off
rem Runs the complete test suite with the executables from build_windows.bat
rem (or from the ready-made ones in the windows\ folder).
setlocal
set BIN=build
if not exist %BIN%\jfs_tools.exe set BIN=windows
if not exist results mkdir results
%BIN%\jfs_unit.exe || exit /b 1
%BIN%\jfs_tools.exe all --out results --scripts tests\scripts || exit /b 1
echo.
echo Everything passed. Results are in the results folder.
endlocal
