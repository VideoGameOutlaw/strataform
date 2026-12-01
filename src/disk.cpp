#include "disk.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <utility>

namespace strata {

FileDisk::FileDisk(const std::string& path, u32 create_blocks, bool readonly) {
  int flags = readonly ? O_RDONLY : O_RDWR;
  if (create_blocks) flags |= O_CREAT;
  fd_ = ::open(path.c_str(), flags | O_CLOEXEC, 0644);
  if (fd_ < 0) throw Error(errno, "cannot open image " + path);
  try {
    struct stat st {};
    if (fstat(fd_, &st) != 0) throw Error(errno, "cannot stat image " + path);
    if (!S_ISREG(st.st_mode)) throw Error(EINVAL, path + " is not a regular file");
    // Two writers, or a reader beside a writer, would each work from their own idea of free space.
    if (flock(fd_, (readonly ? LOCK_SH : LOCK_EX) | LOCK_NB) != 0 && errno == EWOULDBLOCK)
      throw Error(EBUSY, "image " + path + " is in use");
    if (create_blocks) {
      resize(0);
      resize(create_blocks);
    } else {
      if (u64(st.st_size) / kBlock > UINT32_MAX) throw Error(EFBIG, path + " is too large");
      nblocks_ = u32(u64(st.st_size) / kBlock);
    }
  } catch (...) {
    ::close(fd_);
    throw;
  }
}

FileDisk::~FileDisk() { ::close(fd_); }

void FileDisk::read(u32 at, u32 n, char* out) {
  if (u64(at) + n > nblocks_) throw Error(EIO, "read past end of device");
  size_t want = size_t(n) * kBlock, got = 0;
  while (got < want) {
    ssize_t r = pread(fd_, out + got, want - got, off_t(at) * kBlock + off_t(got));
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) throw Error(EIO, "device read failed");
    got += size_t(r);
  }
}

void FileDisk::write(u32 at, std::string_view d) {
  if (u64(at) + d.size() / kBlock > nblocks_) throw Error(EIO, "write past end of device");
  size_t put = 0;
  while (put < d.size()) {
    ssize_t r = pwrite(fd_, d.data() + put, d.size() - put, off_t(at) * kBlock + off_t(put));
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) throw Error(EIO, "device write failed");
    put += size_t(r);
  }
}

void FileDisk::flush() {
#if defined(__APPLE__)
  // F_FULLFSYNC reaches the medium; plain fsync on macOS stops at the drive cache.
  if (fcntl(fd_, F_FULLFSYNC) == 0) return;
#endif
  if (fsync(fd_) != 0) throw Error(EIO, "device flush failed");
}

void FileDisk::trim(u32 at, u32 n) {
  off_t off = off_t(at) * kBlock, len = off_t(n) * kBlock;
#if defined(__APPLE__)
  struct fpunchhole ph {};
  ph.fp_offset = off;
  ph.fp_length = len;
  fcntl(fd_, F_PUNCHHOLE, &ph);  // advisory: failure leaves the old bytes in place
#elif defined(FALLOC_FL_PUNCH_HOLE)
  (void)!fallocate(fd_, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, off, len);
#else
  (void)off, (void)len;
#endif
}

void FileDisk::resize(u32 b) {
  if (ftruncate(fd_, off_t(b) * kBlock) != 0) throw Error(errno, "cannot resize image");
  nblocks_ = b;
}

void MemDisk::read(u32 at, u32 n, char* out) {
  std::lock_guard lock(mu);
  if (u64(at) + n > data.size()) throw Error(EIO, "read past end of device");
  reads++;
  for (u32 i = 0; i < n; i++) {
    if (data[at + i])
      memcpy(out + size_t(i) * kBlock, data[at + i]->data(), kBlock);
    else
      memset(out + size_t(i) * kBlock, 0, kBlock);
  }
}

void MemDisk::write(u32 at, std::string_view d) {
  std::lock_guard lock(mu);
  if (u64(at) + d.size() / kBlock > data.size()) throw Error(EIO, "write past end of device");
  writes++;
  for (size_t i = 0; i * kBlock < d.size(); i++)
    data[at + i] = std::make_shared<const Bytes>(d.substr(i * kBlock, kBlock));
}

void MemDisk::trim(u32 at, u32 n) {
  std::lock_guard lock(mu);
  trims += n;
  for (u32 i = 0; i < n && at + i < data.size(); i++) data[at + i] = nullptr;
}

void MemDisk::flip(u32 block, u32 byte, u8 mask) {
  std::lock_guard lock(mu);
  Bytes b = data.at(block) ? *data[block] : Bytes(kBlock, 0);
  b.at(byte) = char(u8(b[byte]) ^ mask);
  data[block] = std::make_shared<const Bytes>(std::move(b));
}

void RecordingDisk::write(u32 at, std::string_view d) {
  MemDisk::write(at, d);
  for (u32 i = 0; size_t(i) * kBlock < d.size(); i++)
    trace->events.push_back({DiskEvent::kWrite, dev, at + i, data[at + i], 0});
}

void RecordingDisk::trim(u32 at, u32 n) {
  auto zero = std::make_shared<const Bytes>(kBlock, char(0));
  MemDisk::trim(at, n);
  for (u32 i = 0; i < n; i++) trace->events.push_back({DiskEvent::kWrite, dev, at + i, zero, 0});
}

void RecordingDisk::flush() {
  MemDisk::flush();
  trace->events.push_back({DiskEvent::kFlush, dev, 0, nullptr, 0});
}

void LatencyDisk::read(u32 at, u32 n, char* out) {
  std::lock_guard lock(mu_);
  clock_us += (head_ == at ? 0 : seek_us) + n * block_us;
  head_ = u64(at) + n;
  inner->read(at, n, out);
}

void LatencyDisk::write(u32 at, std::string_view d) {
  std::lock_guard lock(mu_);
  queue_.emplace_back(at, u32(d.size() / kBlock));
  inner->write(at, d);
}

void LatencyDisk::flush() {
  std::lock_guard lock(mu_);
  std::sort(queue_.begin(), queue_.end());
  for (auto [at, n] : queue_) {
    clock_us += (head_ == at ? 0 : seek_us) + n * block_us;
    head_ = u64(at) + n;
  }
  queue_.clear();
  clock_us += flush_us;
  inner->flush();
}

}  // namespace strata
