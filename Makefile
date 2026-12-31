# JournalFS - build, test and benchmark.
#   make            build journalfs (CLI), jfs_tools (test harness) and jfs_unit (unit tests)
#   make test       unit tests + all demo/crash scripts           (about 5 seconds)
#   make check      the complete suite: unit tests, scripts, exhaustive crash sweeps,
#                   crash-during-recovery, fuzzing, stress and benchmarks (about 1 minute)
#   make check-quick  the same with smaller sweeps
#   make charts     draw the charts from results/*.csv           (needs python3 + matplotlib)
#   make asan       unit tests + quick suite under AddressSanitizer/UBSanitizer
#   make tsan       multi-threaded stress test under ThreadSanitizer
#   make demo       the scripted crash -> recovery demonstration
#   make windows    cross-compile Windows .exe files with MinGW (needs mingw-w64, posix threads)
#   make clean

CXX      ?= g++
CXXFLAGS ?= -O2 -g
STD      := -std=c++17
WARN     := -Wall -Wextra
INC      := -Isrc -Itools
BUILD    := build

LIB_SRC  := src/layout.cpp src/device.cpp src/fs_core.cpp src/fs_ops.cpp src/journal.cpp src/fsck.cpp src/shell.cpp
LIB_OBJ  := $(LIB_SRC:src/%.cpp=$(BUILD)/%.o)
TOOL_SRC := $(wildcard tools/*.cpp)
TOOL_OBJ := $(TOOL_SRC:tools/%.cpp=$(BUILD)/tools_%.o)

all: $(BUILD)/journalfs $(BUILD)/jfs_tools $(BUILD)/jfs_unit

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/%.o: src/%.cpp | $(BUILD)
	$(CXX) $(STD) $(CXXFLAGS) $(WARN) $(INC) -MMD -MP -c $< -o $@

$(BUILD)/tools_%.o: tools/%.cpp | $(BUILD)
	$(CXX) $(STD) $(CXXFLAGS) $(WARN) $(INC) -MMD -MP -c $< -o $@

$(BUILD)/unit_tests.o: tests/unit_tests.cpp | $(BUILD)
	$(CXX) $(STD) $(CXXFLAGS) $(WARN) $(INC) -MMD -MP -c $< -o $@

$(BUILD)/journalfs: $(BUILD)/main.o $(LIB_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ -pthread

$(BUILD)/jfs_tools: $(TOOL_OBJ) $(LIB_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ -pthread

$(BUILD)/jfs_unit: $(BUILD)/unit_tests.o $(LIB_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ -pthread

test: all
	$(BUILD)/jfs_unit
	$(BUILD)/jfs_tools scripts --out results --scripts tests/scripts

check: all
	mkdir -p results
	$(BUILD)/jfs_unit
	$(BUILD)/jfs_tools all --out results --scripts tests/scripts

check-quick: all
	mkdir -p results
	$(BUILD)/jfs_unit
	$(BUILD)/jfs_tools all --quick --out results --scripts tests/scripts

demo: all
	$(BUILD)/journalfs run tests/scripts/12_same_crash_with_and_without_journal.jfs --mode both
	$(BUILD)/journalfs run tests/scripts/06_crash_after_commit.jfs --mode journal

charts:
	python3 tools/make_charts.py results charts

ASAN_FLAGS := -std=c++17 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -Wall -Wextra $(INC)
asan: | $(BUILD)
	$(CXX) $(ASAN_FLAGS) tests/unit_tests.cpp $(LIB_SRC) -o $(BUILD)/jfs_unit_asan -pthread
	$(CXX) $(ASAN_FLAGS) tools/*.cpp $(LIB_SRC) -o $(BUILD)/jfs_tools_asan -pthread
	$(BUILD)/jfs_unit_asan
	mkdir -p $(BUILD)/asan_results
	$(BUILD)/jfs_tools_asan all --quick --out $(BUILD)/asan_results --scripts tests/scripts

tsan: | $(BUILD)
	$(CXX) -std=c++17 -O1 -g -fsanitize=thread $(INC) tools/*.cpp $(LIB_SRC) -o $(BUILD)/jfs_tools_tsan -pthread
	mkdir -p $(BUILD)/tsan_results
	$(BUILD)/jfs_tools_tsan stress --out $(BUILD)/tsan_results --threads 8 --iterations 600

WINCXX := x86_64-w64-mingw32-g++-posix
windows: | $(BUILD)
	mkdir -p $(BUILD)/windows
	$(WINCXX) $(STD) -O2 $(WARN) -static $(INC) src/*.cpp -o $(BUILD)/windows/journalfs.exe
	$(WINCXX) $(STD) -O2 $(WARN) -static $(INC) tools/*.cpp $(LIB_SRC) -o $(BUILD)/windows/jfs_tools.exe
	$(WINCXX) $(STD) -O2 $(WARN) -static $(INC) tests/unit_tests.cpp $(LIB_SRC) -o $(BUILD)/windows/jfs_unit.exe

clean:
	rm -rf $(BUILD)

-include $(BUILD)/*.d

.PHONY: all test check check-quick demo charts asan tsan windows clean
