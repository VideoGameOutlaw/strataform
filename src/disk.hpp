// Block devices: image files, memory images and the recording disk used by the crash simulator.
#pragma once
#include <atomic>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "util.hpp"

namespace strata {

// One device. Offsets and lengths are in 4 KiB blocks. Writes may be reordered
// freely between two flush() calls; flush() is the only ordering primitive.
struct Disk {
  virtual ~Disk() = default;
  virtual u32 blocks() const = 0;
  virtual void read(u32 at, u32 n, char* out) = 0;
  virtual void write(u32 at, std::string_view data) = 0;
  virtual void flush() = 0;
  virtual void trim(u32 at, u32 n) = 0;
  virtual void resize(u32 blocks) = 0;
};
using DiskP = std::shared_ptr<Disk>;

struct FileDisk : Disk {
  // Creates or opens an image. `create_blocks` > 0 creates (or truncates) the file.
  FileDisk(const std::string& path, u32 create_blocks, bool readonly);
  ~FileDisk() override;
  FileDisk(const FileDisk&) = delete;
  FileDisk& operator=(const FileDisk&) = delete;
  u32 blocks() const override { return nblocks_; }
  void read(u32 at, u32 n, char* out) override;
  void write(u32 at, std::string_view data) override;
  void flush() override;
  void trim(u32 at, u32 n) override;
  void resize(u32 blocks) override;

 private:
  int fd_ = -1;
  u32 nblocks_ = 0;
};

// Sparse memory image. Copying one is cheap: blocks are shared and never mutated.
struct MemDisk : Disk {
  std::vector<std::shared_ptr<const Bytes>> data;
  u64 reads = 0, writes = 0, flushes = 0, trims = 0;
  std::mutex mu;
  explicit MemDisk(u32 blocks) : data(blocks) {}
  MemDisk(const MemDisk& o) : Disk(), data(o.data) {}
  u32 blocks() const override { return u32(data.size()); }
  void read(u32 at, u32 n, char* out) override;
  void write(u32 at, std::string_view d) override;
  void flush() override { flushes++; }
  void trim(u32 at, u32 n) override;
  void resize(u32 b) override { data.resize(b); }
  void flip(u32 block, u32 byte, u8 mask);  // fault injection: silent corruption
};

// Every write and flush issued by a pool, in order, across all of its devices.
struct DiskEvent {
  enum Kind { kWrite, kFlush, kMark } kind;
  int dev;
  u32 block;
  std::shared_ptr<const Bytes> data;  // kWrite: one block
  u64 mark;                           // kMark: value supplied by the workload
};
struct DiskTrace {
  std::vector<DiskEvent> events;
  void mark(u64 v) { events.push_back({DiskEvent::kMark, -1, 0, nullptr, v}); }
};

struct RecordingDisk : MemDisk {
  std::shared_ptr<DiskTrace> trace;
  int dev;
  RecordingDisk(const MemDisk& base, std::shared_ptr<DiskTrace> t, int d)
      : MemDisk(base), trace(std::move(t)), dev(d) {}
  void write(u32 at, std::string_view d) override;
  void flush() override;
  void trim(u32 at, u32 n) override;  // recorded as writing zeros
};

// Wraps a disk with a virtual clock: seek cost for non-sequential access plus transfer time.
// Writes between flushes are queued and serviced in block order, as a real disk would.
struct LatencyDisk : Disk {
  DiskP inner;
  double seek_us, block_us, flush_us;
  double clock_us = 0;
  LatencyDisk(DiskP d, double seek, double per_block, double flush_cost)
      : inner(std::move(d)), seek_us(seek), block_us(per_block), flush_us(flush_cost) {}
  u32 blocks() const override { return inner->blocks(); }
  void read(u32 at, u32 n, char* out) override;
  void write(u32 at, std::string_view data) override;
  void flush() override;
  void trim(u32 at, u32 n) override { inner->trim(at, n); }
  void resize(u32 b) override { inner->resize(b); }

 private:
  std::mutex mu_;
  u64 head_ = 0;
  std::vector<std::pair<u32, u32>> queue_;
};

}  // namespace strata
