cmake_minimum_required(VERSION 3.16)
project(JournalFS VERSION 1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()

find_package(Threads REQUIRED)

# ---- the file system itself: block device + crash injector, journal, fs, fsck, shell
add_library(jfs_core STATIC
  src/layout.cpp src/device.cpp src/journal.cpp src/fs_core.cpp src/fs_ops.cpp src/fsck.cpp src/shell.cpp)
target_include_directories(jfs_core PUBLIC src)
target_link_libraries(jfs_core PUBLIC Threads::Threads)
if(MSVC)
  target_compile_options(jfs_core PRIVATE /W4 /permissive-)
else()
  target_compile_options(jfs_core PRIVATE -Wall -Wextra)
endif()

# ---- command line program: mkfs / shell / run / fsck / info
add_executable(journalfs src/main.cpp)
target_link_libraries(journalfs PRIVATE jfs_core)

# ---- test and benchmark harness: scripts, crash sweeps, fuzz, stress, bench
add_executable(jfs_tools
  tools/jfs_tools.cpp tools/workload.cpp tools/sweep.cpp tools/fuzz.cpp tools/stress.cpp tools/bench.cpp)
target_include_directories(jfs_tools PRIVATE tools)
target_link_libraries(jfs_tools PRIVATE jfs_core)

# ---- unit tests
add_executable(jfs_unit tests/unit_tests.cpp)
target_link_libraries(jfs_unit PRIVATE jfs_core)

# ---- ctest
enable_testing()
add_test(NAME unit_tests COMMAND jfs_unit)
add_test(NAME scripts
         COMMAND jfs_tools scripts --out ${CMAKE_BINARY_DIR}/results --scripts ${CMAKE_SOURCE_DIR}/tests/scripts)
add_test(NAME crash_sweeps_quick
         COMMAND jfs_tools sweep --quick --out ${CMAKE_BINARY_DIR}/results)
add_test(NAME crash_during_recovery
         COMMAND jfs_tools recovery --out ${CMAKE_BINARY_DIR}/results)
add_test(NAME fuzz_quick
         COMMAND jfs_tools fuzz --quick --out ${CMAKE_BINARY_DIR}/results)
add_test(NAME stress_quick
         COMMAND jfs_tools stress --quick --out ${CMAKE_BINARY_DIR}/results)
file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/results)
