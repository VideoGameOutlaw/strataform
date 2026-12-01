// An mmap-like view of a file: pages are faulted in on first touch and written back on sync().
// Unlike a kernel mapping it is private until sync(), and not coherent with other handles.
#pragma once
#include <algorithm>
#include <map>

#include "volume.hpp"

namespace strata {

class Mapping {
 public:
  Mapping(Volume& v, i64 fd, u64 off, u64 len) : v_(v), fd_(fd), off_(off), len_(len) {
    if (off % kBlock) throw Error(EINVAL, "mapping must start on a page boundary");
  }
  ~Mapping() { sync(); }
  Mapping(const Mapping&) = delete;
  Mapping& operator=(const Mapping&) = delete;

  // A pointer to page `i` (4096 bytes; bytes past the end of the file read as zero).
  char* page(u64 i, bool will_write) {
    if (i * kBlock >= len_) throw Error(EFAULT, "page outside the mapping");
    auto& p = pages_[i];
    if (!p.data) {
      p.data = std::make_unique<char[]>(kBlock);
      memset(p.data.get(), 0, kBlock);
      i64 r = v_.pread(fd_, p.data.get(), kBlock, off_ + i * kBlock);
      if (r < 0) throw Error(int(-r), "page fault failed");
    }
    p.dirty |= will_write;
    return p.data.get();
  }
  // Writes dirty pages back, never past the end of the file. Durable after a later fsync.
  i64 sync() {
    Stat st;
    i64 r = v_.fstat(fd_, st);
    if (r < 0) return r;
    for (auto& [i, p] : pages_) {
      u64 at = off_ + i * kBlock;
      if (!p.dirty || at >= st.size) continue;
      u64 n = std::min<u64>(kBlock, std::min(st.size - at, off_ + len_ - at));
      r = v_.pwrite(fd_, {p.data.get(), size_t(n)}, at);
      if (r < 0) return r;
      p.dirty = false;
    }
    return 0;
  }
  size_t resident() const { return pages_.size(); }

 private:
  struct Page {
    std::unique_ptr<char[]> data;
    bool dirty = false;
  };
  Volume& v_;
  i64 fd_;
  u64 off_, len_;
  std::map<u64, Page> pages_;
};

}  // namespace strata
