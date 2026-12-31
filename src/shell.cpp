// JournalFS - shell and script interpreter implementation.
#include "shell.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>

namespace jfs {

// ------------------------------------------------------------------- utilities
std::string unescapeText(const std::string& s) {
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '\\' && i + 1 < s.size()) {
      char c = s[++i];
      switch (c) {
        case 'n': out += '\n'; break;
        case 't': out += '\t'; break;
        case '\\': out += '\\'; break;
        case '"': out += '"'; break;
        default: out += '\\'; out += c; break;
      }
    } else {
      out += s[i];
    }
  }
  return out;
}

std::string generateData(size_t n, uint64_t seed) {
  std::string out(n, '\0');
  uint64_t x = seed * 0x9E3779B97F4A7C15ULL + 0x1234567ULL;
  for (size_t i = 0; i < n; ++i) {
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    out[i] = static_cast<char>((x * 0x2545F4914F6CDD1DULL) >> 56);
  }
  return out;
}

static std::string trim(const std::string& s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
  while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
  return s.substr(a, b - a);
}

static void tokenize(const std::string& s, std::vector<std::string>& toks, std::vector<size_t>& pos) {
  size_t i = 0;
  while (i < s.size()) {
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
    if (i >= s.size()) break;
    pos.push_back(i);
    std::string tok;
    if (s[i] == '"') {
      ++i;
      while (i < s.size() && s[i] != '"') {
        if (s[i] == '\\' && i + 1 < s.size()) {
          tok += s[i];
          ++i;
        }
        tok += s[i++];
      }
      if (i < s.size()) ++i;
      tok = unescapeText(tok);
    } else {
      while (i < s.size() && !std::isspace(static_cast<unsigned char>(s[i]))) tok += s[i++];
    }
    toks.push_back(tok);
  }
}

std::string Shell::Args::rest(size_t i) const {
  if (i >= pos.size()) return "";
  std::string r = trim(line.substr(pos[i]));
  if (r.size() >= 2 && r.front() == '"' && r.back() == '"') {
    // only strip the quotes when they enclose the whole remainder
    bool inner = false;
    for (size_t k = 1; k + 1 < r.size(); ++k)
      if (r[k] == '"' && r[k - 1] != '\\') inner = true;
    if (!inner) r = r.substr(1, r.size() - 2);
  }
  return r;
}

static uint32_t parseUint(const std::string& s, const char* what) {
  try {
    size_t used = 0;
    unsigned long long v = std::stoull(s, &used, 0);
    if (used != s.size() || v > 0xFFFFFFFFULL) throw std::invalid_argument("x");
    return static_cast<uint32_t>(v);
  } catch (const std::exception&) {
    throw std::runtime_error(std::string("expected a number for ") + what + ", got '" + s + "'");
  }
}

// ----------------------------------------------------------------- construction
Shell::Shell(std::ostream& out) : out_(out), table_(makeTable()) {}
Shell::~Shell() = default;

void Shell::attach(std::unique_ptr<BlockDevice> dev) {
  fs_.reset();
  dev_ = std::move(dev);
  crashed_ = false;
  cwd_ = "/";
  haveMount_ = false;
  haveFsck_ = false;
  snapshots_.clear();
  trace_ = false;
  refreshLayout();
}

void Shell::refreshLayout() {
  haveLayout_ = false;
  if (!dev_) return;
  dev_->setTracer(nullptr);
  Block b = newBlock();
  dev_->read(0, b.data());
  haveLayout_ = layout_.decode(b);
  if (trace_) {
    dev_->setTracer([this](bool w, uint32_t blk) {
      out_ << "    " << (w ? "W" : "R") << " block " << std::setw(5) << blk << "  " << blockKind(blk) << "\n";
    });
  }
}

std::string Shell::blockKind(uint32_t blk) const {
  if (!haveLayout_) return "";
  const Superblock& s = layout_;
  if (blk == 0) return "superblock";
  if (blk == s.journal_start) return "journal superblock";
  if (blk < s.journal_start + s.journal_blocks) return "journal log";
  if (blk < s.bbmap_start) return "inode bitmap";
  if (blk < s.itable_start) return "block bitmap";
  if (blk < s.data_start) return "inode table";
  return "data region";
}

void Shell::say(const std::string& s) { out_ << s << "\n"; }

void Shell::fail(const std::string& msg) {
  out_ << "error: " << msg << "\n";
  if (scriptMode_) {
    ++failures_;
    if (!where_.empty()) out_ << "       (" << where_ << ")\n";
  }
}

void Shell::need() const {
  if (!fs_ || !fs_->mounted())
    throw ShellError(crashed_ ? "power is off: type 'mount' to boot the machine again" : "not mounted: type 'mount' first");
}

void Shell::needUnmounted() const {
  if (fs_ && fs_->mounted()) throw ShellError("the file system is mounted: 'umount' it first");
}

std::string Shell::abs(const std::string& p) const {
  std::string full = p.empty() ? cwd_ : (p[0] == '/' ? p : (cwd_ == "/" ? "/" + p : cwd_ + "/" + p));
  std::vector<std::string> parts;
  std::string cur;
  for (size_t i = 0; i <= full.size(); ++i) {
    if (i == full.size() || full[i] == '/') {
      if (cur == "..") {
        if (!parts.empty()) parts.pop_back();
      } else if (!cur.empty() && cur != ".") {
        parts.push_back(cur);
      }
      cur.clear();
    } else {
      cur += full[i];
    }
  }
  std::string r;
  for (auto& s : parts) r += "/" + s;
  return r.empty() ? "/" : r;
}

std::string Shell::prompt() const {
  if (!mounted()) return "jfs(unmounted)> ";
  return "jfs:" + cwd_ + "> ";
}

void Shell::shutdown() {
  if (mounted()) {
    try {
      fs_->unmount();
    } catch (const std::exception&) {
    }
  }
}

// ------------------------------------------------------------------ crash handling
void Shell::onCrash(const std::string& why) {
  crashed_ = true;
  fs_.reset();
  cwd_ = "/";
  out_ << "*** POWER LOSS: " << why << "\n";
}

// ------------------------------------------------------------------- execution
bool Shell::execute(const std::string& rawLine) {
  std::string line = trim(rawLine);
  if (line.empty()) return true;
  if (line[0] == '#') {
    if (echo_) out_ << line << "\n";
    return true;
  }
  // [journal] / [nojournal] prefixes select the mode a line applies to
  if (line.rfind("[journal]", 0) == 0 || line.rfind("[nojournal]", 0) == 0) {
    bool wantJournal = line[1] == 'j';
    if (wantJournal != defaultJournal_) return true;
    line = trim(line.substr(line.find(']') + 1));
    if (line.empty()) return true;
  }
  if (echo_) out_ << "jfs> " << line << "\n";
  exit_ = false;
  try {
    dispatch(line);
  } catch (const CrashException& e) {
    onCrash(e.what());
  } catch (const FsError& e) {
    fail(e.what());
  } catch (const IoError& e) {
    fail(e.what());
  } catch (const ShellError& e) {
    fail(e.what());
  } catch (const std::runtime_error& e) {
    fail(e.what());
  }
  return !exit_;
}

void Shell::dispatch(const std::string& line) {
  Args a;
  a.line = line;
  std::vector<std::string> toks;
  std::vector<size_t> pos;
  tokenize(line, toks, pos);
  if (toks.empty()) return;
  std::string cmd = toks[0];
  a.t.assign(toks.begin() + 1, toks.end());
  a.pos.assign(pos.begin() + 1, pos.end());
  auto it = table_.find(cmd);
  if (it == table_.end()) throw ShellError("unknown command '" + cmd + "' (type 'help')");
  it->second.fn(*this, a);
}

int Shell::runStream(std::istream& in, const std::string& name) {
  int before = failures_;
  std::string line;
  int lineno = 0;
  bool oldScript = scriptMode_;
  scriptMode_ = true;
  ++depth_;
  while (std::getline(in, line)) {
    ++lineno;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    where_ = name + ":" + std::to_string(lineno);
    if (!execute(line)) break;
  }
  --depth_;
  scriptMode_ = oldScript;
  where_.clear();
  return failures_ - before;
}

int Shell::runFile(const std::string& path) {
  std::ifstream f(path);
  if (!f) throw ShellError("cannot open script: " + path);
  return runStream(f, path);
}

// ---------------------------------------------------------------------- mount
void Shell::doMount(const Args& a) {
  if (!dev_) throw ShellError("no disk image attached");
  needUnmounted();
  MountOptions o;
  o.journal = defaultJournal_;
  for (const auto& t : a.t) {
    if (t == "-n" || t == "--no-journal") o.journal = false;
    else if (t == "-j" || t == "--journal") o.journal = true;
    else if (t == "--no-barriers") o.barriers = false;
    else throw ShellError("usage: mount [-n|--no-journal] [-j|--journal] [--no-barriers]");
  }
  if (dev_->poweredOff()) dev_->powerOn();
  crashed_ = false;
  fs_ = std::make_unique<FileSystem>(*dev_);
  MountInfo info;
  try {
    info = fs_->mount(o);
  } catch (const CrashException&) {
    throw;  // handled by execute(): power loss while mounting (e.g. during recovery)
  } catch (...) {
    fs_.reset();
    throw;
  }
  lastMount_ = info;
  haveMount_ = true;
  lastMountedJournal_ = o.journal;
  cwd_ = "/";
  refreshLayout();
  out_ << "mounted: journal " << (o.journal ? "ON" : "OFF") << (o.barriers ? "" : ", write barriers OFF") << "\n";
  if (!info.wasDirty) {
    out_ << "  previous shutdown: clean\n";
  } else {
    out_ << "  previous shutdown: NOT CLEAN (crash detected)\n";
    out_ << "  recovery: " << info.note << "\n";
  }
}

// ---------------------------------------------------------------------- crash
void Shell::doCrash(const Args& a) {
  if (!dev_) throw ShellError("no disk image attached");
  const std::string usage =
      "usage: crash now | after <N> | torn <N> [sectors] | at <point> [k] | off | status | reorder [seed] [all|none|random|off]";
  if (a.t.empty()) throw ShellError(usage);
  const std::string& k = a.t[0];
  if (k == "now") {
    if (!mounted() && !crashed_) throw ShellError("nothing to crash: not mounted");
    dev_->powerLoss("manual power failure");
    onCrash("manual power failure");
  } else if (k == "after" && a.t.size() == 2) {
    dev_->armAfterWrites(parseUint(a.t[1], "N"));
    say("crash armed: " + dev_->armedDescription());
  } else if (k == "torn" && (a.t.size() == 2 || a.t.size() == 3)) {
    uint32_t mask = 0x0F;
    if (a.t.size() == 3) {
      // surviving sectors given as 8 digits (0/1), sector 0 first, e.g. 11110000 = first half only
      const std::string& m = a.t[2];
      if (m.size() != 8 || m.find_first_not_of("01") != std::string::npos)
        throw ShellError("the sector pattern needs 8 digits of 0/1, e.g. 11110000");
      mask = 0;
      for (int i = 0; i < 8; ++i)
        if (m[i] == '1') mask |= 1u << i;
    }
    try {
      dev_->armTornWrite(parseUint(a.t[1], "N"), static_cast<uint8_t>(mask));
    } catch (const IoError& e) {
      throw ShellError(e.what());
    }
    say("crash armed: " + dev_->armedDescription());
  } else if (k == "at" && (a.t.size() == 2 || a.t.size() == 3)) {
    static const char* const known[] = {"home_after_inodes", "home_after_bitmaps", "home_after_dirs",
                                        "journal_after_desc", "journal_after_data", "journal_after_commit",
                                        "journal_after_jsb"};
    bool ok = false;
    for (auto n : known) ok = ok || a.t[1] == n;
    if (!ok) {
      std::string list;
      for (auto n : known) list += std::string(list.empty() ? "" : ", ") + n;
      throw ShellError("unknown crash point '" + a.t[1] + "' (known: " + list + ")");
    }
    dev_->armAtPoint(a.t[1], a.t.size() == 3 ? parseUint(a.t[2], "k") : 1);
    say("crash armed: " + dev_->armedDescription());
  } else if (k == "off") {
    dev_->disarm();
    say("crash disarmed");
  } else if (k == "status") {
    say(dev_->armedDescription() + (dev_->poweredOff() ? " (power is off)" : ""));
  } else if (k == "reorder") {
    uint64_t seed = 1;
    ReorderKeep keep = ReorderKeep::Random;
    for (size_t i = 1; i < a.t.size(); ++i) {
      if (a.t[i] == "all") keep = ReorderKeep::All;
      else if (a.t[i] == "none") keep = ReorderKeep::None;
      else if (a.t[i] == "random") keep = ReorderKeep::Random;
      else if (a.t[i] == "off") {
        dev_->disableReorder();
        say("volatile write cache model: off");
        return;
      } else seed = parseUint(a.t[i], "seed");
    }
    dev_->enableReorder(seed, keep);
    say("volatile write cache model: ON (a crash keeps " +
        std::string(keep == ReorderKeep::All ? "all" : keep == ReorderKeep::None ? "none" : "a random subset") +
        " of the writes since the last barrier)");
  } else {
    throw ShellError(usage);
  }
}

// ----------------------------------------------------------------------- fsck
void Shell::doFsck(const Args& a) {
  if (!dev_) throw ShellError("no disk image attached");
  needUnmounted();
  bool repair = false;
  for (const auto& t : a.t) {
    if (t == "-r" || t == "--repair") repair = true;
    else throw ShellError("usage: fsck [-r]");
  }
  if (dev_->poweredOff()) {
    dev_->powerOn();  // the machine reboots into fsck
    crashed_ = false;
  }
  lastFsck_ = fsck(*dev_, repair);
  haveFsck_ = true;
  out_ << lastFsck_.toString();
}

// ----------------------------------------------------------------------- tree
void Shell::printTree(const std::string& path, const std::string& prefix, int depth) {
  if (depth > 40) return;
  auto entries = fs_->list(path);
  for (size_t i = 0; i < entries.size(); ++i) {
    bool last = i + 1 == entries.size();
    const auto& e = entries[i];
    out_ << prefix << (last ? "`-- " : "|-- ") << e.name;
    if (e.type == T_DIR) out_ << "/\n";
    else out_ << "  (" << e.size << " B)\n";
    if (e.type == T_DIR) printTree(path == "/" ? "/" + e.name : path + "/" + e.name, prefix + (last ? "    " : "|   "), depth + 1);
  }
}

// ---------------------------------------------------------------- info / jdump
void Shell::doInfo() {
  if (!dev_) throw ShellError("no disk image attached");
  refreshLayout();
  if (!haveLayout_) {
    say("no JournalFS file system on this image (run mkfs)");
    return;
  }
  const Superblock& s = layout_;
  out_ << "JournalFS image: " << dev_->numBlocks() << " blocks x " << BLOCK_SIZE << " bytes = "
       << (static_cast<uint64_t>(dev_->numBlocks()) * BLOCK_SIZE) / 1024 << " KB\n";
  auto region = [&](const char* name, uint32_t start, uint32_t n) {
    out_ << "  " << std::left << std::setw(16) << name << std::right << "blocks " << std::setw(6) << start << " .. "
         << std::setw(6) << (start + n - 1) << "  (" << n << ")\n";
  };
  region("superblock", 0, 1);
  region("journal", s.journal_start, s.journal_blocks);
  region("inode bitmap", s.ibmap_start, s.ibmap_blocks);
  region("block bitmap", s.bbmap_start, s.bbmap_blocks);
  region("inode table", s.itable_start, s.itable_blocks);
  region("data region", s.data_start, s.dataBlocks());
  out_ << "  inodes: " << s.ninodes << ", state on disk: " << (s.state == STATE_CLEAN ? "clean" : "DIRTY")
       << ", mounts so far: " << s.mount_count << "\n";
  out_ << "  " << (mounted() ? "mounted, journal " + std::string(fs_->journalEnabled() ? "ON" : "OFF") : "not mounted") << "\n";
}

void Shell::doJdump() {
  if (!dev_) throw ShellError("no disk image attached");
  refreshLayout();
  if (!haveLayout_) throw ShellError("no JournalFS file system on this image");
  Block b = newBlock();
  dev_->setTracer(nullptr);
  dev_->read(layout_.journal_start, b.data());
  JournalSB j;
  if (!j.decode(b)) {
    say("journal superblock: DAMAGED");
  } else {
    out_ << "journal superblock: " << j.log_blocks << " log blocks, last checkpointed transaction #" << j.last_ckpt_seq << "\n";
    PendingTxn t = readPendingTxn(*dev_, layout_, j);
    if (!t.haveDesc) {
      say("pending transaction: none");
    } else {
      out_ << "pending transaction: #" << t.seq << ", " << t.targets.size() << " blocks ("
           << (t.committed ? "COMMITTED - recovery will replay it" : "NOT committed - recovery will discard it") << ")\n";
      for (size_t i = 0; i < t.targets.size(); ++i)
        out_ << "    log " << (i + 1) << " -> block " << t.targets[i] << "  " << blockKind(t.targets[i]) << "\n";
    }
  }
  if (trace_) {
    dev_->setTracer([this](bool w, uint32_t blk) {
      out_ << "    " << (w ? "W" : "R") << " block " << std::setw(5) << blk << "  " << blockKind(blk) << "\n";
    });
  }
}

// --------------------------------------------------------------------- expect
void Shell::doExpect(const Args& a) {
  if (a.t.empty()) throw ShellError("usage: expect <what> ... (see 'help expect')");
  const std::string& w = a.t[0];
  ++expectations_;
  auto check = [&](bool ok, const std::string& what) {
    if (ok) return;
    ++failures_;
    out_ << "EXPECT FAILED: " << what;
    if (!where_.empty()) out_ << "  (" << where_ << ")";
    out_ << "\n";
  };
  if (w == "fsck") {
    if (!haveFsck_) throw ShellError("run 'fsck' before 'expect fsck ...'");
    if (a.t.size() < 2) throw ShellError("usage: expect fsck clean|pristine|dirty|code <CODE>|nocode <CODE>");
    const std::string& k = a.t[1];
    if (k == "clean") check(lastFsck_.clean(), "fsck should report a consistent file system");
    else if (k == "pristine") check(lastFsck_.pristine(), "fsck should report a clean, consistent file system with no warnings");
    else if (k == "dirty") check(!lastFsck_.clean(), "fsck should have found inconsistencies");
    else if (k == "code" && a.t.size() == 3) check(lastFsck_.hasCode(a.t[2]), "fsck should have reported " + a.t[2]);
    else if (k == "nocode" && a.t.size() == 3) check(!lastFsck_.hasCode(a.t[2]), "fsck should not have reported " + a.t[2]);
    else throw ShellError("usage: expect fsck clean|pristine|dirty|code <CODE>|nocode <CODE>");
  } else if (w == "exists" && a.t.size() == 2) {
    need();
    check(fs_->exists(abs(a.t[1])), a.t[1] + " should exist");
  } else if (w == "missing" && a.t.size() == 2) {
    need();
    check(!fs_->exists(abs(a.t[1])), a.t[1] + " should not exist");
  } else if (w == "content" && a.t.size() >= 2) {
    need();
    std::string want = unescapeText(a.rest(2));
    std::string got;
    try {
      got = fs_->readFile(abs(a.t[1]));
    } catch (const FsError& e) {
      check(false, a.t[1] + " could not be read: " + e.what());
      return;
    }
    if (got != want) {
      std::string g = got.size() > 60 ? got.substr(0, 60) + "..." : got;
      check(false, a.t[1] + " has wrong content (" + std::to_string(got.size()) + " bytes, starts with '" + g + "')");
    }
  } else if (w == "size" && a.t.size() == 3) {
    need();
    uint32_t want = parseUint(a.t[2], "size");
    uint32_t got = 0;
    try {
      got = fs_->stat(abs(a.t[1])).size;
    } catch (const FsError& e) {
      check(false, a.t[1] + " could not be examined: " + e.what());
      return;
    }
    check(got == want, a.t[1] + " should be " + std::to_string(want) + " bytes but is " + std::to_string(got));
  } else if (w == "count" && a.t.size() == 3) {
    need();
    uint32_t want = parseUint(a.t[2], "count");
    size_t got = 0;
    try {
      got = fs_->list(abs(a.t[1])).size();
    } catch (const FsError& e) {
      check(false, a.t[1] + " could not be listed: " + e.what());
      return;
    }
    check(got == want, a.t[1] + " should have " + std::to_string(want) + " entries but has " + std::to_string(got));
  } else if (w == "recovery" && a.t.size() == 2) {
    if (!haveMount_) throw ShellError("mount first");
    const std::string& k = a.t[1];
    if (k == "replayed") check(lastMount_.replayed, "mount should have replayed a committed transaction");
    else if (k == "discarded") check(lastMount_.discarded, "mount should have discarded an uncommitted transaction");
    else if (k == "none") check(lastMount_.wasDirty && !lastMount_.replayed && !lastMount_.discarded, "mount should have found a dirty file system with an empty journal");
    else if (k == "clean") check(!lastMount_.wasDirty, "the previous shutdown should have been clean");
    else if (k == "dirty") check(lastMount_.wasDirty, "the previous shutdown should have been unclean");
    else throw ShellError("usage: expect recovery replayed|discarded|none|clean|dirty");
  } else if (w == "crashed" && a.t.size() == 1) {
    check(crashed_, "a power failure should have happened");
  } else if (w == "notcrashed" && a.t.size() == 1) {
    check(!crashed_, "no power failure should have happened");
  } else if (w == "mounted" && a.t.size() == 1) {
    check(mounted(), "the file system should be mounted");
  } else if (w == "same" && a.t.size() == 3) {
    need();
    std::string x, y;
    try {
      x = fs_->readFile(abs(a.t[1]));
      y = fs_->readFile(abs(a.t[2]));
    } catch (const FsError& e) {
      check(false, std::string("cannot compare: ") + e.what());
      return;
    }
    check(x == y, a.t[1] + " and " + a.t[2] + " should have identical contents");
  } else if (w == "error" && a.t.size() >= 2) {
    bool failed = false;
    try {
      dispatch(a.rest(1));
    } catch (const FsError&) {
      failed = true;
    } catch (const ShellError&) {
      failed = true;
    } catch (const IoError&) {
      failed = true;
    }
    check(failed, "'" + a.rest(1) + "' should have failed");
  } else {
    throw ShellError("unknown expectation (see 'help')");
  }
}

// --------------------------------------------------------------- command table
std::map<std::string, Shell::Command> Shell::makeTable() {
  std::map<std::string, Command> t;
  auto add = [&](const std::string& name, const std::string& usage, const std::string& help,
                 std::function<void(Shell&, const Args&)> fn) { t[name] = Command{usage, help, std::move(fn)}; };
  auto args = [](const Args& a, size_t min, size_t max, const char* usage) {
    if (a.t.size() < min || a.t.size() > max) throw ShellError(std::string("usage: ") + usage);
  };

  add("help", "help", "show this list", [](Shell& s, const Args&) {
    s.out_ << "Commands (paths may be relative to the current directory):\n";
    for (const auto& kv : s.table_) {
      if (kv.first == "quit") continue;  // alias of exit
      s.out_ << "  " << std::left << std::setw(46) << kv.second.usage << kv.second.help << "\n";
    }
    s.out_ << "Lines starting with [journal] or [nojournal] run only in that mode; '#' starts a comment.\n"
              "expect forms: fsck clean|pristine|dirty|code X|nocode X, exists P, missing P, content P TEXT, size P N,\n"
              "              same P1 P2,\n"
              "              count DIR N, recovery replayed|discarded|none|clean|dirty, crashed, notcrashed, mounted,\n"
              "              error COMMAND\n"
              "crash forms:  now | after N | torn N [11110000] | at POINT [k] | off | status | reorder [seed] [all|none|random|off]\n"
              "crash points: home_after_inodes home_after_bitmaps home_after_dirs journal_after_desc\n"
              "              journal_after_data journal_after_commit journal_after_jsb\n";
  });
  add("ls", "ls [path]", "list a directory", [args](Shell& s, const Args& a) {
    args(a, 0, 1, "ls [path]");
    s.need();
    std::string p = s.abs(a.t.empty() ? "" : a.t[0]);
    StatInfo st = s.fs_->stat(p);
    if (st.type != T_DIR) {
      s.out_ << "-  " << std::setw(5) << st.ino << " " << std::setw(8) << st.size << "  " << p << "\n";
      return;
    }
    for (const auto& e : s.fs_->list(p))
      s.out_ << (e.type == T_DIR ? "d" : "-") << "  " << std::setw(5) << e.ino << " " << std::setw(8) << e.size << "  "
             << e.name << (e.type == T_DIR ? "/" : "") << "\n";
  });
  add("tree", "tree [path]", "show the directory tree", [args](Shell& s, const Args& a) {
    args(a, 0, 1, "tree [path]");
    s.need();
    std::string p = s.abs(a.t.empty() ? "" : a.t[0]);
    s.out_ << p << "\n";
    s.printTree(p, "", 0);
  });
  add("mkdir", "mkdir <path>...", "create directories", [](Shell& s, const Args& a) {
    if (a.t.empty()) throw ShellError("usage: mkdir <path>...");
    s.need();
    for (const auto& p : a.t) s.fs_->mkdir(s.abs(p));
  });
  add("rmdir", "rmdir <path>...", "remove empty directories", [](Shell& s, const Args& a) {
    if (a.t.empty()) throw ShellError("usage: rmdir <path>...");
    s.need();
    for (const auto& p : a.t) s.fs_->rmdir(s.abs(p));
  });
  add("touch", "touch <path>...", "create empty files (if missing)", [](Shell& s, const Args& a) {
    if (a.t.empty()) throw ShellError("usage: touch <path>...");
    s.need();
    for (const auto& p : a.t)
      if (!s.fs_->exists(s.abs(p))) s.fs_->createFile(s.abs(p));
  });
  add("write", "write <path> <text>", "create or replace a file with the text (\\n, \\t allowed)", [](Shell& s, const Args& a) {
    if (a.t.empty()) throw ShellError("usage: write <path> <text>");
    s.need();
    s.fs_->writeFile(s.abs(a.t[0]), unescapeText(a.rest(1)));
  });
  add("append", "append <path> <text>", "append the text to a file (created if missing)", [](Shell& s, const Args& a) {
    if (a.t.empty()) throw ShellError("usage: append <path> <text>");
    s.need();
    s.fs_->appendFile(s.abs(a.t[0]), unescapeText(a.rest(1)));
  });
  add("cat", "cat <path>", "print a file", [args](Shell& s, const Args& a) {
    args(a, 1, 1, "cat <path>");
    s.need();
    std::string d = s.fs_->readFile(s.abs(a.t[0]));
    if (d.size() > 2000) {
      s.out_ << d.substr(0, 2000) << "\n... (" << (d.size() - 2000) << " more bytes)\n";
    } else {
      s.out_ << d;
      if (d.empty() || d.back() != '\n') s.out_ << "\n";
    }
  });
  add("rm", "rm <path>...", "remove files", [](Shell& s, const Args& a) {
    if (a.t.empty()) throw ShellError("usage: rm <path>...");
    s.need();
    for (const auto& p : a.t) s.fs_->removeFile(s.abs(p));
  });
  add("mv", "mv <from> <to>", "rename or move a file or directory", [args](Shell& s, const Args& a) {
    args(a, 2, 2, "mv <from> <to>");
    s.need();
    s.fs_->rename(s.abs(a.t[0]), s.abs(a.t[1]));
  });
  add("stat", "stat <path>", "show inode information", [args](Shell& s, const Args& a) {
    args(a, 1, 1, "stat <path>");
    s.need();
    StatInfo st = s.fs_->stat(s.abs(a.t[0]));
    s.out_ << "  inode " << st.ino << "  type " << (st.type == T_DIR ? "directory" : "file") << "  size " << st.size
           << " bytes  blocks " << st.blocks << "  links " << st.links << "\n";
  });
  add("cd", "cd <path>", "change directory", [args](Shell& s, const Args& a) {
    args(a, 0, 1, "cd <path>");
    s.need();
    std::string p = s.abs(a.t.empty() ? "/" : a.t[0]);
    if (s.fs_->stat(p).type != T_DIR) throw ShellError("not a directory: " + p);
    s.cwd_ = p;
  });
  add("pwd", "pwd", "print the current directory", [](Shell& s, const Args&) { s.say(s.cwd_); });
  add("put", "put <host-file> <path>", "copy a file from the host into the file system", [args](Shell& s, const Args& a) {
    args(a, 2, 2, "put <host-file> <path>");
    s.need();
    std::ifstream f(a.t[0], std::ios::binary);
    if (!f) throw ShellError("cannot read host file: " + a.t[0]);
    std::string data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    s.fs_->writeFile(s.abs(a.t[1]), data);
  });
  add("get", "get <path> <host-file>", "copy a file out of the file system", [args](Shell& s, const Args& a) {
    args(a, 2, 2, "get <path> <host-file>");
    s.need();
    std::string data = s.fs_->readFile(s.abs(a.t[0]));
    std::ofstream f(a.t[1], std::ios::binary | std::ios::trunc);
    if (!f) throw ShellError("cannot write host file: " + a.t[1]);
    f.write(data.data(), static_cast<std::streamsize>(data.size()));
  });
  add("genfile", "genfile <path> <bytes> [seed]", "write deterministic pseudo-random data", [args](Shell& s, const Args& a) {
    args(a, 2, 3, "genfile <path> <bytes> [seed]");
    s.need();
    s.fs_->writeFile(s.abs(a.t[0]), generateData(parseUint(a.t[1], "bytes"), a.t.size() > 2 ? parseUint(a.t[2], "seed") : 1));
  });
  add("genappend", "genappend <path> <bytes> [seed]", "append deterministic pseudo-random data", [args](Shell& s, const Args& a) {
    args(a, 2, 3, "genappend <path> <bytes> [seed]");
    s.need();
    s.fs_->appendFile(s.abs(a.t[0]), generateData(parseUint(a.t[1], "bytes"), a.t.size() > 2 ? parseUint(a.t[2], "seed") : 1));
  });
  add("hash", "hash <path>", "print size and CRC-32 of a file", [args](Shell& s, const Args& a) {
    args(a, 1, 1, "hash <path>");
    s.need();
    std::string d = s.fs_->readFile(s.abs(a.t[0]));
    char buf[32];
    std::snprintf(buf, sizeof buf, "%08x", crc32(reinterpret_cast<const uint8_t*>(d.data()), d.size()));
    s.out_ << "  " << d.size() << " bytes, crc32 " << buf << "\n";
  });
  add("df", "df", "show free blocks and inodes", [](Shell& s, const Args&) {
    s.need();
    FsUsage u = s.fs_->usage();
    s.out_ << "  data blocks: " << u.dataBlocks << " total, " << u.freeBlocks << " free\n"
           << "  inodes:      " << u.totalInodes << " total, " << u.freeInodes << " free\n";
  });
  add("info", "info", "show the on-disk layout and mount state", [](Shell& s, const Args&) { s.doInfo(); });
  add("stats", "stats [reset]", "show block I/O counters", [](Shell& s, const Args& a) {
    if (!s.dev_) throw ShellError("no disk image attached");
    if (!a.t.empty() && a.t[0] == "reset") {
      s.dev_->resetStats();
      if (s.fs_) s.fs_->resetStats();
      return;
    }
    s.out_ << "  device: " << s.dev_->readCount() << " reads, " << s.dev_->writeCount() << " writes, " << s.dev_->flushCount()
           << " barriers\n";
    if (s.fs_) {
      const FsStats& st = s.fs_->stats();
      s.out_ << "  file system: " << st.txns << " transactions, " << st.txnBlocks << " metadata blocks, " << st.journalWrites
             << " journal writes, " << st.homeWrites << " home writes, " << st.dataWrites << " data writes\n";
    }
  });
  add("journal", "journal", "show journal status", [](Shell& s, const Args&) {
    s.need();
    s.say("  " + s.fs_->journalStatus());
  });
  add("jdump", "jdump", "show the journal contents (works on an unmounted disk)", [](Shell& s, const Args&) { s.doJdump(); });
  add("trace", "trace on|off", "print every block read and write", [](Shell& s, const Args& a) {
    if (!s.dev_) throw ShellError("no disk image attached");
    if (a.t.size() != 1 || (a.t[0] != "on" && a.t[0] != "off")) throw ShellError("usage: trace on|off");
    s.trace_ = a.t[0] == "on";
    s.refreshLayout();
    if (!s.trace_) s.dev_->setTracer(nullptr);
  });
  add("hexdump", "hexdump <block> [bytes]", "dump the start of a disk block", [](Shell& s, const Args& a) {
    if (!s.dev_) throw ShellError("no disk image attached");
    if (a.t.empty() || a.t.size() > 2) throw ShellError("usage: hexdump <block> [bytes]");
    uint32_t blk = parseUint(a.t[0], "block");
    uint32_t len = a.t.size() == 2 ? parseUint(a.t[1], "bytes") : 64;
    if (len > BLOCK_SIZE) len = BLOCK_SIZE;
    Block b = newBlock();
    s.dev_->setTracer(nullptr);
    s.dev_->read(blk, b.data());
    s.refreshLayout();
    for (uint32_t i = 0; i < len; i += 16) {
      s.out_ << "  " << std::hex << std::setfill('0') << std::setw(4) << i << std::dec << std::setfill(' ') << "  ";
      for (uint32_t k = 0; k < 16 && i + k < len; ++k) s.out_ << std::hex << std::setfill('0') << std::setw(2) << int(b[i + k]) << std::dec << std::setfill(' ') << " ";
      s.out_ << " ";
      for (uint32_t k = 0; k < 16 && i + k < len; ++k) s.out_ << (std::isprint(b[i + k]) ? char(b[i + k]) : '.');
      s.out_ << "\n";
    }
  });
  add("mkfs", "mkfs [inodes] [journal-blocks]", "format the disk image (destroys all data)", [](Shell& s, const Args& a) {
    if (!s.dev_) throw ShellError("no disk image attached");
    if (a.t.size() > 2) throw ShellError("usage: mkfs [inodes] [journal-blocks]");
    s.needUnmounted();
    if (s.dev_->poweredOff()) s.dev_->powerOn();
    s.crashed_ = false;
    FileSystem::mkfs(*s.dev_, a.t.size() > 0 ? parseUint(a.t[0], "inodes") : 0,
                     a.t.size() > 1 ? parseUint(a.t[1], "journal-blocks") : DEFAULT_JOURNAL_BLOCKS);
    s.refreshLayout();
    s.say("formatted " + std::to_string(s.dev_->numBlocks()) + " blocks");
  });
  add("mount", "mount [-n] [--no-barriers]", "mount (and recover if needed); -n = journal off", [](Shell& s, const Args& a) { s.doMount(a); });
  add("umount", "umount", "unmount cleanly", [](Shell& s, const Args&) {
    s.need();
    s.fs_->unmount();
    s.fs_.reset();
    s.cwd_ = "/";
    s.say("unmounted (clean)");
  });
  add("mode", "mode [journal|nojournal]", "choose how 'mount' mounts by default", [](Shell& s, const Args& a) {
    if (a.t.size() > 1) throw ShellError("usage: mode [journal|nojournal]");
    if (a.t.size() == 1) {
      if (a.t[0] == "journal") s.defaultJournal_ = true;
      else if (a.t[0] == "nojournal") s.defaultJournal_ = false;
      else throw ShellError("usage: mode [journal|nojournal]");
    }
    s.say(std::string("default mount mode: journal ") + (s.defaultJournal_ ? "ON" : "OFF"));
  });
  add("fsck", "fsck [-r]", "check (and with -r repair) the unmounted image", [](Shell& s, const Args& a) { s.doFsck(a); });
  add("crash", "crash now|after N|torn N [sectors]|at POINT [k]|off|status|reorder ...", "simulate power failures", [](Shell& s, const Args& a) { s.doCrash(a); });
  add("poweroff", "poweroff", "cut the power without unmounting, then leave", [](Shell& s, const Args&) {
    if (s.dev_ && s.mounted()) s.dev_->powerLoss("power switched off without unmounting");
    s.fs_.reset();
    s.exit_ = true;
  });
  add("snapshot", "snapshot <name>", "remember the current durable disk contents", [args](Shell& s, const Args& a) {
    args(a, 1, 1, "snapshot <name>");
    if (!s.dev_) throw ShellError("no disk image attached");
    s.snapshots_[a.t[0]] = s.dev_->durableImage();
    s.say("snapshot '" + a.t[0] + "' saved");
  });
  add("restore", "restore <name>", "put a snapshot back on the disk (unmounted only)", [args](Shell& s, const Args& a) {
    args(a, 1, 1, "restore <name>");
    if (!s.dev_) throw ShellError("no disk image attached");
    s.needUnmounted();
    auto it = s.snapshots_.find(a.t[0]);
    if (it == s.snapshots_.end()) throw ShellError("no such snapshot: " + a.t[0]);
    s.dev_->restoreImage(it->second);
    s.crashed_ = false;
    s.refreshLayout();
    s.say("snapshot '" + a.t[0] + "' restored");
  });
  add("run", "run <script>", "run a script file", [args](Shell& s, const Args& a) {
    args(a, 1, 1, "run <script>");
    if (s.depth_ > 8) throw ShellError("scripts nested too deeply");
    std::string saved = s.where_;
    s.runFile(a.t[0]);
    s.where_ = saved;
  });
  add("expect", "expect <condition> ...", "check a condition (failures are counted)", [](Shell& s, const Args& a) { s.doExpect(a); });
  add("repeat", "repeat <n> <command with %d>", "run a command n times, %d = 0..n-1", [](Shell& s, const Args& a) {
    if (a.t.size() < 2) throw ShellError("usage: repeat <n> <command with %d>");
    uint32_t n = parseUint(a.t[0], "n");
    std::string tmpl = a.rest(1);
    for (uint32_t i = 0; i < n; ++i) {
      std::string line;
      for (size_t k = 0; k < tmpl.size(); ++k) {
        if (tmpl[k] == '%' && k + 1 < tmpl.size() && tmpl[k + 1] == 'd') {
          line += std::to_string(i);
          ++k;
        } else {
          line += tmpl[k];
        }
      }
      s.dispatch(line);
    }
  });
  add("echo", "echo <text>", "print text", [](Shell& s, const Args& a) { s.say(unescapeText(a.rest(0))); });
  add("exit", "exit", "unmount cleanly and leave", [](Shell& s, const Args&) {
    s.shutdown();
    s.exit_ = true;
  });
  t["quit"] = t["exit"];
  return t;
}

}  // namespace jfs
