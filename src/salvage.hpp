// Recovers what can still be read from a damaged pool, without writing to it.
#pragma once
#include "volume.hpp"

namespace strata {

struct SalvagedFile {
  Bytes path;
  u32 mode = 0;
  Bytes data;      // file content or symlink target
  bool damaged = false;  // some records could not be read and were replaced by zeros
};
struct SalvageReport {
  std::string method;  // "uberblock <txg>" or "leaf scan"
  u64 files = 0, dirs = 0, damaged = 0, leaves = 0;
  bool incomplete = false;  // part of the metadata could not be read, so more may be missing
};

// Tries the newest readable uberblock first, then older ones, then a scan of every block for
// orphaned B+tree leaves. `raw` forces the scan. When no uberblock survives, images are
// matched to slots by column checksums and the default record size is assumed.
SalvageReport salvage(const std::vector<DiskP>& disks, const OpenOptions& o, bool raw,
                      const std::function<void(const SalvagedFile&)>& emit);

}  // namespace strata
