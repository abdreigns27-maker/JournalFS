// JournalFS - interactive shell and script interpreter.
//
// The shell is the "user interface" of the project: it mounts the image, runs file
// commands, injects crashes, recovers, runs fsck and checks expectations. The same
// command language is used interactively and in the crash-test scripts (*.jfs).
#pragma once

#include <functional>
#include <iosfwd>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "device.h"
#include "fs.h"
#include "fsck.h"

namespace jfs {

class Shell {
 public:
  explicit Shell(std::ostream& out);
  ~Shell();

  // ---- configuration ----
  void setDefaultJournal(bool on) { defaultJournal_ = on; }
  bool defaultJournal() const { return defaultJournal_; }
  void setEchoCommands(bool on) { echo_ = on; }
  void setScriptMode(bool on) { scriptMode_ = on; }  // unexpected errors count as failures
  void attach(std::unique_ptr<BlockDevice> dev);
  BlockDevice* device() { return dev_.get(); }
  FileSystem* fs() { return fs_.get(); }
  bool mounted() const { return fs_ && fs_->mounted(); }
  bool crashed() const { return crashed_; }

  // ---- running commands ----
  // Executes one line. Returns false when the user asked to leave the shell.
  bool execute(const std::string& line);
  // Runs a whole script. Returns the number of failures (failed expectations and,
  // in script mode, unexpected errors).
  int runStream(std::istream& in, const std::string& name);
  int runFile(const std::string& path);
  int failures() const { return failures_; }
  int expectationsRun() const { return expectations_; }  // `expect` commands executed so far
  void resetFailures() { failures_ = 0; }
  // Unmounts cleanly if mounted.
  void shutdown();
  std::string prompt() const;

 private:
  struct Args {
    std::string line;
    std::vector<std::string> t;  // tokens after the command name
    std::vector<size_t> pos;     // offset of each token in `line`
    std::string rest(size_t i) const;
  };
  struct Command {
    std::string usage;
    std::string help;
    std::function<void(Shell&, const Args&)> fn;
  };
  struct ShellError : std::runtime_error {
    using std::runtime_error::runtime_error;
  };

  static std::map<std::string, Command> makeTable();
  void dispatch(const std::string& line);
  void onCrash(const std::string& why);
  void need() const;
  void needUnmounted() const;
  std::string abs(const std::string& p) const;
  void fail(const std::string& msg);
  void say(const std::string& s);
  std::string blockKind(uint32_t blk) const;
  void refreshLayout();
  void doMount(const Args& a);
  void doCrash(const Args& a);
  void doExpect(const Args& a);
  void doFsck(const Args& a);
  void printTree(const std::string& path, const std::string& prefix, int depth);
  void doJdump();
  void doInfo();

  std::ostream& out_;
  std::unique_ptr<BlockDevice> dev_;
  std::unique_ptr<FileSystem> fs_;
  bool defaultJournal_ = true;
  bool echo_ = false;
  bool scriptMode_ = false;
  bool crashed_ = false;
  bool lastMountedJournal_ = true;
  int failures_ = 0;
  int expectations_ = 0;
  int depth_ = 0;               // nesting of `run`
  std::string cwd_ = "/";
  std::string where_;           // "script:line" for messages
  MountInfo lastMount_;
  bool haveMount_ = false;
  FsckReport lastFsck_;
  bool haveFsck_ = false;
  Superblock layout_;
  bool haveLayout_ = false;
  bool trace_ = false;
  bool exit_ = false;
  std::map<std::string, std::vector<uint8_t>> snapshots_;
  std::map<std::string, Command> table_;
};

// Decodes the escapes \n \t \\ \" in script text.
std::string unescapeText(const std::string& s);

// Deterministic pseudo-random bytes (used by `genfile` and by the test tools).
std::string generateData(size_t n, uint64_t seed);

}  // namespace jfs
