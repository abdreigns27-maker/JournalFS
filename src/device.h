// JournalFS - block device with a built-in crash injector.
//
// The device is the only code that touches the disk image. It can be backed by a
// real file (the normal case) or by memory (used by the fast test harness).
//
// Crash model
//   * Default ("in-order") model: every write is durable as soon as it returns,
//     and writes become durable in the order they were issued.
//   * Optional "volatile cache" model (enableReorder): writes only become durable at
//     flush() (a write barrier). When power fails, an arbitrary subset of the writes
//     issued since the last flush may have reached the disk. This is how real disks
//     with write caches behave and is used to prove that the barriers are correct.
//   * A write can also be "torn": only the first half of the block reaches the disk.
#pragma once

#include <cstdint>
#include <fstream>
#include <functional>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

#include "layout.h"

namespace jfs {

struct IoError : std::runtime_error {
  using std::runtime_error::runtime_error;
};

// Thrown by the device when the simulated power fails. Nothing in the file system
// may catch it except the shell/test harness: it models the machine stopping.
class CrashException : public std::exception {
 public:
  explicit CrashException(std::string desc) : desc_(std::move(desc)) {}
  const char* what() const noexcept override { return desc_.c_str(); }

 private:
  std::string desc_;
};

enum class CrashKind { None, AfterWrites, TornWrite, AtPoint };
enum class ReorderKeep { Random, All, None };

class BlockDevice {
 public:
  BlockDevice() = default;
  BlockDevice(const BlockDevice&) = delete;
  BlockDevice& operator=(const BlockDevice&) = delete;

  static std::unique_ptr<BlockDevice> createImage(const std::string& path, uint32_t nblocks);
  static std::unique_ptr<BlockDevice> openImage(const std::string& path);
  static std::unique_ptr<BlockDevice> memory(uint32_t nblocks);
  static std::unique_ptr<BlockDevice> fromBytes(std::vector<uint8_t> image);

  uint32_t numBlocks() const { return nblocks_; }
  const std::string& path() const { return path_; }
  bool fileBacked() const { return file_.is_open(); }

  void read(uint32_t blk, uint8_t* out);
  void write(uint32_t blk, const uint8_t* in);
  void flush();  // write barrier

  // ---- crash injection ----
  void armAfterWrites(uint64_t n);   // crash once n more writes have completed
  // The n-th write from now is torn, then power fails. Bit i of sectorMask says whether the i-th
  // 512-byte sector of that block reaches the disk (default: only the first half, 0x0F).
  void armTornWrite(uint64_t n, uint8_t sectorMask = 0x0F);
  void armAtPoint(const std::string& name, uint32_t occurrence = 1);
  void disarm();
  bool armed() const { return plan_.kind != CrashKind::None; }
  std::string armedDescription() const;
  void reachPoint(const std::string& name);  // called by the file system at named points
  void powerLoss(const std::string& why);    // immediate power failure ("crash now")
  void powerOn();  // a failure armed while the power was off stays armed (e.g. to hit the recovery)
  bool poweredOff() const { return off_; }
  const std::string& lastCrash() const { return lastCrash_; }

  // ---- volatile write cache model ----
  void enableReorder(uint64_t seed, ReorderKeep keep = ReorderKeep::Random);
  void disableReorder();  // pending writes are flushed (made durable) first
  bool reorderEnabled() const { return reorder_; }

  // ---- statistics / tracing ----
  uint64_t readCount() const { return reads_; }
  uint64_t writeCount() const { return writes_; }
  uint64_t flushCount() const { return flushes_; }
  uint64_t writesSinceArm() const { return sinceArm_; }
  void resetStats() { reads_ = writes_ = flushes_ = 0; }
  void setTracer(std::function<void(bool isWrite, uint32_t blk)> f) { tracer_ = std::move(f); }

  // ---- images ----
  std::vector<uint8_t> durableImage() const;          // what would survive power loss now
  std::unique_ptr<BlockDevice> cloneMemory() const;   // memory copy of durableImage()
  void saveImage(const std::string& path) const;
  void restoreImage(const std::vector<uint8_t>& image);  // replaces the whole contents (same size)

 private:
  struct Pending {
    uint32_t blk;
    std::vector<uint8_t> data;  // the full block image
    uint8_t mask = 0xFF;        // which 512-byte sectors of it reach the disk (less than 0xFF if torn)
  };
  struct Plan {
    CrashKind kind = CrashKind::None;
    uint64_t n = 0;
    std::string point;
    uint32_t occurrence = 1;
    uint32_t seen = 0;
    uint8_t tearMask = 0x0F;
    bool armedWhileOff = false;  // armed while the power was off: stays armed through powerOn()
  };

  void persist(uint32_t blk, const uint8_t* data, uint8_t mask);
  void finalizeCrash();
  [[noreturn]] void crash(const std::string& desc);

  uint32_t nblocks_ = 0;
  std::string path_;
  std::fstream file_;
  std::vector<uint8_t> mem_;      // what reads see (the OS cache)
  std::vector<uint8_t> durable_;  // reorder mode only: what is really on disk
  std::vector<Pending> pending_;  // reorder mode only: written, not yet flushed
  bool reorder_ = false;
  ReorderKeep keep_ = ReorderKeep::Random;
  std::mt19937_64 rng_;
  Plan plan_;
  bool off_ = false;
  std::string lastCrash_;
  uint64_t reads_ = 0, writes_ = 0, flushes_ = 0, sinceArm_ = 0;
  std::function<void(bool, uint32_t)> tracer_;
};

}  // namespace jfs
