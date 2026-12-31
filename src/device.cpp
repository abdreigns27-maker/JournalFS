#include "device.h"

#include <algorithm>
#include <cstring>
#include <iterator>

namespace jfs {

// --------------------------------------------------------------- construction
std::unique_ptr<BlockDevice> BlockDevice::createImage(const std::string& path, uint32_t nblocks) {
  if (nblocks == 0) throw IoError("image must have at least one block");
  {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) throw IoError("cannot create image file: " + path);
    std::vector<char> zeros(BLOCK_SIZE * 64, 0);
    uint64_t remaining = static_cast<uint64_t>(nblocks) * BLOCK_SIZE;
    while (remaining > 0) {
      size_t chunk = static_cast<size_t>(std::min<uint64_t>(remaining, zeros.size()));
      out.write(zeros.data(), static_cast<std::streamsize>(chunk));
      remaining -= chunk;
    }
    if (!out) throw IoError("failed while writing image file: " + path);
  }
  return openImage(path);
}

std::unique_ptr<BlockDevice> BlockDevice::openImage(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) throw IoError("cannot open image file: " + path);
  std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  in.close();
  if (bytes.empty() || bytes.size() % BLOCK_SIZE != 0)
    throw IoError("image size is not a multiple of the block size: " + path);
  auto dev = std::make_unique<BlockDevice>();
  dev->nblocks_ = static_cast<uint32_t>(bytes.size() / BLOCK_SIZE);
  dev->mem_ = std::move(bytes);
  dev->path_ = path;
  dev->file_.open(path, std::ios::binary | std::ios::in | std::ios::out);
  if (!dev->file_) throw IoError("cannot open image file for writing: " + path);
  return dev;
}

std::unique_ptr<BlockDevice> BlockDevice::memory(uint32_t nblocks) {
  if (nblocks == 0) throw IoError("image must have at least one block");
  auto dev = std::make_unique<BlockDevice>();
  dev->nblocks_ = nblocks;
  dev->mem_.assign(static_cast<size_t>(nblocks) * BLOCK_SIZE, 0);
  return dev;
}

std::unique_ptr<BlockDevice> BlockDevice::fromBytes(std::vector<uint8_t> image) {
  if (image.empty() || image.size() % BLOCK_SIZE != 0) throw IoError("bad image size");
  auto dev = std::make_unique<BlockDevice>();
  dev->nblocks_ = static_cast<uint32_t>(image.size() / BLOCK_SIZE);
  dev->mem_ = std::move(image);
  return dev;
}

// ------------------------------------------------------------------- block I/O
void BlockDevice::read(uint32_t blk, uint8_t* out) {
  if (blk >= nblocks_) throw IoError("read past end of device: block " + std::to_string(blk));
  std::memcpy(out, mem_.data() + static_cast<size_t>(blk) * BLOCK_SIZE, BLOCK_SIZE);
  ++reads_;
  if (tracer_) tracer_(false, blk);
}

void BlockDevice::persist(uint32_t blk, const uint8_t* data, uint8_t mask) {
  constexpr size_t SECTOR = 512;
  // Write the selected 512-byte sectors, one contiguous run at a time.
  for (size_t s = 0; s < 8;) {
    if (!(mask & (1u << s))) {
      ++s;
      continue;
    }
    size_t e = s;
    while (e < 8 && (mask & (1u << e))) ++e;
    size_t off = s * SECTOR, len = (e - s) * SECTOR;
    if (reorder_) std::memcpy(durable_.data() + static_cast<size_t>(blk) * BLOCK_SIZE + off, data + off, len);
    if (file_.is_open()) {
      file_.seekp(static_cast<std::streamoff>(blk) * BLOCK_SIZE + static_cast<std::streamoff>(off));
      file_.write(reinterpret_cast<const char*>(data + off), static_cast<std::streamsize>(len));
      if (!file_) throw IoError("write to image file failed: " + path_);
    }
    s = e;
  }
}

void BlockDevice::write(uint32_t blk, const uint8_t* in) {
  if (off_) throw CrashException("power is off");
  if (blk >= nblocks_) throw IoError("write past end of device: block " + std::to_string(blk));

  uint8_t mask = 0xFF;
  bool torn = false;
  if (plan_.kind == CrashKind::AfterWrites && sinceArm_ >= plan_.n) {
    crash("power lost after " + std::to_string(plan_.n) + " block writes (the next write, block " +
          std::to_string(blk) + ", never happened)");
  }
  if (plan_.kind == CrashKind::TornWrite && sinceArm_ + 1 == plan_.n) {
    torn = true;
    mask = plan_.tearMask;
  }

  // The volatile view only shows the sectors that were really written.
  for (size_t s = 0; s < 8; ++s)
    if (mask & (1u << s)) std::memcpy(mem_.data() + static_cast<size_t>(blk) * BLOCK_SIZE + s * 512, in + s * 512, 512);
  if (reorder_) {
    Pending p;
    p.blk = blk;
    p.data.assign(in, in + BLOCK_SIZE);
    p.mask = mask;
    pending_.push_back(std::move(p));
  } else {
    persist(blk, in, mask);
  }
  ++writes_;
  ++sinceArm_;
  if (tracer_) tracer_(true, blk);

  if (torn) {
    size_t sectors = 0;
    for (size_t s = 0; s < 8; ++s) sectors += (mask >> s) & 1u;
    crash("power lost during write #" + std::to_string(plan_.n) + " (block " + std::to_string(blk) + " was only partly written: " +
          std::to_string(sectors) + " of 8 sectors)");
  }
}

void BlockDevice::flush() {
  if (off_) return;
  ++flushes_;
  if (reorder_) {
    for (const Pending& w : pending_) persist(w.blk, w.data.data(), w.mask);
    pending_.clear();
  }
  if (file_.is_open()) file_.flush();
}

// ------------------------------------------------------------ crash injection
void BlockDevice::armAfterWrites(uint64_t n) {
  plan_ = Plan();
  plan_.armedWhileOff = off_;
  plan_.kind = CrashKind::AfterWrites;
  plan_.n = n;
  sinceArm_ = 0;
}

void BlockDevice::armTornWrite(uint64_t n, uint8_t sectorMask) {
  if (n == 0) throw IoError("torn write index starts at 1");
  if (sectorMask == 0 || sectorMask == 0xFF) throw IoError("a torn write must keep some, but not all, of the 8 sectors");
  plan_ = Plan();
  plan_.armedWhileOff = off_;
  plan_.kind = CrashKind::TornWrite;
  plan_.n = n;
  plan_.tearMask = sectorMask;
  sinceArm_ = 0;
}

void BlockDevice::armAtPoint(const std::string& name, uint32_t occurrence) {
  plan_ = Plan();
  plan_.armedWhileOff = off_;
  plan_.kind = CrashKind::AtPoint;
  plan_.point = name;
  plan_.occurrence = occurrence == 0 ? 1 : occurrence;
  sinceArm_ = 0;
}

void BlockDevice::disarm() { plan_ = Plan(); }

std::string BlockDevice::armedDescription() const {
  switch (plan_.kind) {
    case CrashKind::None: return "not armed";
    case CrashKind::AfterWrites: return "crash after " + std::to_string(plan_.n) + " more block writes";
    case CrashKind::TornWrite: {
      std::string bits;
      for (int s = 0; s < 8; ++s) bits += (plan_.tearMask >> s) & 1 ? '1' : '0';
      return "torn write on write #" + std::to_string(plan_.n) + " (sectors that survive: " + bits + ")";
    }
    case CrashKind::AtPoint:
      return "crash at point '" + plan_.point + "' (occurrence " + std::to_string(plan_.occurrence) + ")";
  }
  return "";
}

void BlockDevice::reachPoint(const std::string& name) {
  if (off_ || plan_.kind != CrashKind::AtPoint || plan_.point != name) return;
  if (++plan_.seen >= plan_.occurrence) crash("power lost at crash point '" + name + "'");
}

void BlockDevice::finalizeCrash() {
  if (!reorder_) return;
  for (const Pending& w : pending_) {
    bool keep = keep_ == ReorderKeep::All ||
                (keep_ == ReorderKeep::Random && (rng_() & 1ULL));
    if (keep) persist(w.blk, w.data.data(), w.mask);
  }
  pending_.clear();
  mem_ = durable_;
  if (file_.is_open()) file_.flush();
}

void BlockDevice::crash(const std::string& desc) {
  finalizeCrash();
  off_ = true;
  lastCrash_ = desc;
  plan_ = Plan();
  throw CrashException(desc);
}

void BlockDevice::powerLoss(const std::string& why) {
  if (off_) return;
  finalizeCrash();
  off_ = true;
  lastCrash_ = why;
  plan_ = Plan();
}

void BlockDevice::powerOn() {
  off_ = false;
  if (plan_.armedWhileOff)
    plan_.armedWhileOff = false;  // the user armed it for the next boot
  else
    plan_ = Plan();
  sinceArm_ = 0;
}

void BlockDevice::enableReorder(uint64_t seed, ReorderKeep keep) {
  reorder_ = true;
  keep_ = keep;
  rng_.seed(seed);
  durable_ = mem_;
  pending_.clear();
}

void BlockDevice::disableReorder() {
  if (!reorder_) return;
  flush();
  reorder_ = false;
  durable_.clear();
  pending_.clear();
}

// --------------------------------------------------------------------- images
std::vector<uint8_t> BlockDevice::durableImage() const { return reorder_ ? durable_ : mem_; }

std::unique_ptr<BlockDevice> BlockDevice::cloneMemory() const { return fromBytes(durableImage()); }

void BlockDevice::saveImage(const std::string& path) const {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) throw IoError("cannot write image: " + path);
  const std::vector<uint8_t>& img = reorder_ ? durable_ : mem_;
  out.write(reinterpret_cast<const char*>(img.data()), static_cast<std::streamsize>(img.size()));
  if (!out) throw IoError("failed while saving image: " + path);
}

void BlockDevice::restoreImage(const std::vector<uint8_t>& image) {
  if (image.size() != static_cast<size_t>(nblocks_) * BLOCK_SIZE) throw IoError("restore: image size differs from the device");
  mem_ = image;
  if (reorder_) durable_ = image;
  pending_.clear();
  off_ = false;
  plan_ = Plan();
  sinceArm_ = 0;
  if (file_.is_open()) {
    file_.seekp(0);
    file_.write(reinterpret_cast<const char*>(image.data()), static_cast<std::streamsize>(image.size()));
    file_.flush();
    if (!file_) throw IoError("restore: write to image file failed");
  }
}

}  // namespace jfs
