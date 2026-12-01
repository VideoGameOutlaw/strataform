// The storage layer: devices, allocation, reference counts, redundancy, uberblocks, intent log.
#pragma once
#include <condition_variable>
#include <map>
#include <mutex>
#include <set>
#include <unordered_map>
#include <utility>

#include "arc.hpp"
#include "btree.hpp"
#include "disk.hpp"

namespace strata {

// Deliberate defects for the planted-bug tests: each must be caught by the crash oracle.
enum class Bug {
  kNone,
  kNoFlushBeforeUber,  // uberblock may reach the disk before the tree it points at
  kNoLogFlush,         // fsync returns before the log record is durable
  kSkipChecksum,       // blocks and log records are accepted without verification
  kReuseFreed,         // freed blocks are reallocated before the freeing commit is durable
  kReorderLog,         // log records share a flush and replay tolerates gaps between them
  kTornTransaction,    // a transaction is split across several log records
  kInPlaceUber,        // the uberblock is always written to one slot
  kSkipLogReplay,
};

struct Layout {
  int parity = 0;        // parity columns per extent
  int max_data = 8;      // widest stripe; 1 makes the pool a (parity + 1)-way mirror
  u32 record = 32768;    // file record size
  bool compress = true, dedup = false, meta_dup = true;
  u32 log_blocks = 64;   // per half of the intent log
  u32 node_cap = 3900;
  std::string passphrase;
  u32 kdf_iters = 20000;
};

struct OpenOptions {
  bool readonly = false, prefetch = false;
  std::string passphrase;
  size_t arc_bytes = size_t(32) << 20;
  size_t dirty_limit = size_t(16) << 20;  // write throttle: commit when this much is pending
  u64 seed = 0;         // 0: seed from the OS
  u64 max_txg = 0;      // salvage: ignore newer uberblocks
  Bug bug = Bug::kNone;
  u32 max_entries = 0;  // trace mode: B+tree fan-out by entry count
};

struct Dev {
  enum State : u8 { kOnline = 1, kMissing = 2, kRemoved = 3, kSpare = 4, kResilver = 5 };
  DiskP disk;
  u64 guid = 0;
  u8 state = kOnline;
  u32 blocks = 0;
  std::vector<u64> used;  // blocks the allocator must not hand out
  std::vector<u64> live;  // blocks owned by content; this is what the space tree records
  u32 free = 0;
  u32 cursor[2] = {};
  std::set<u32> trim;
  u64 bad_columns = 0, io_errors = 0;
  bool usable() const { return disk && (state == kOnline || state == kResilver); }
  bool member() const { return state == kOnline || state == kResilver || state == kMissing; }
};

struct PoolStats {
  std::atomic<u64> healed_columns{0}, unrecoverable{0}, node_writes{0}, data_writes{0}, log_writes{0},
      commits{0}, replayed{0}, prefetched{0}, dedup_hits{0};
};

constexpr u32 kAgBlocks = 1024, kRing = 8, kRingA = 1, kRingB = 9, kLogStart = 17;

class Pool {
 public:
  static void check_layout(const Layout& l, size_t devices, u32 smallest_blocks);  // throws EINVAL
  static std::vector<DiskP> format(std::vector<DiskP> disks, const Layout& l, u64 seed = 0);
  Pool(std::vector<DiskP> disks, const OpenOptions& o);
  Pool(const Layout& l, u64 new_guid);  // blank pool used by format()
  Pool(const Pool&) = delete;
  Pool& operator=(const Pool&) = delete;

  // --- block I/O
  Bp write_block(u8 kind, std::string_view plain, bool compress, u64 birth);
  Bp write_node(const Node& n, u64 birth, bool acct);
  Bytes read_block(const Bp& b);             // verified, decrypted, decompressed plaintext
  Bytes read_stored(const Bp& b, bool deep = false);  // verified stored bytes; heals bad columns
  Bp relocate(const Bp& b);                  // copies the stored bytes to a new place
  CNodeP load_node(const Bp& b);
  std::shared_ptr<const Bytes> load_data(const Bp& b);
  void load_data_hint(const Bp& b, std::string_view plain);  // seeds the cache
  u32 check_columns(const Bp& b);            // number of columns that fail verification
  void resilver_columns(const Bp& b, int dev);

  // --- references and space
  u32 refs(const Bp& b) const;
  void ref(const Bp& b);
  void unref(const Bp& b);  // frees the extent itself (not its children) at zero
  void release_for_cow(const Bp& b, const Node& n);
  u64 free_blocks() const;
  u64 total_blocks() const;
  u64 slop() const;
  bool fits(u64 data_bytes) const;

  // The extent at `addr` was replaced by `now` everywhere: move its count, free its blocks.
  void transfer(const Bp& old, const Bp& now);
  void rewind_cursors();  // aim allocation at the emptiest region, before a defrag

  // --- transaction groups
  u64 open_txg() const { return txg_ + 1; }
  void finish_commit(const Bp& mos);
  const Bp& mos_root() const { return mos_; }
  const Bp& space_root() const { return space_.root(); }
  const Bp& refs_root() const { return reft_.root(); }
  u64 pin();
  void unpin(u64 token);
  void release_freed();
  void quiesce();  // waits until no reader is between lookup and I/O
  u64 trim();

  // --- intent log
  bool log_append(std::string_view payload, bool flush = true);  // false: does not fit, commit instead
  std::vector<Bytes> log_read();

  // --- administration
  int add_device(DiskP d, bool spare);
  void replace_device(int slot, int spare);
  void grow_device(int slot);
  void detach(int slot);  // simulate pulling a device
  void own_accounting() { space_.own_all(), reft_.own_all(); }
  void mark_removed(int slot);
  std::vector<bool> allocatable() const;
  void forbid(int slot) { forbidden_ = slot; }

  std::vector<Dev> devs;
  Layout layout;
  OpenOptions opt;
  PoolStats stats;
  Arc arc;
  u64 guid = 0;
  size_t node_cap;
  u32 max_entries;
  u64 dirty_nodes = 0;
  std::function<void(const Bp&)> on_free_dedup;

  // fsck needs to see the raw accounting.
  const std::unordered_map<u64, u32>& ref_table() const { return refs_; }
  void walk_acct(const std::function<void(const Bp&)>& fn) const;
  struct Uber {
    u64 txg = 0, nonce = 0, guid = 0;
    Bytes body;
  };
  static std::vector<Uber> scan_ubers(const std::vector<DiskP>& disks);
  u64 txg() const { return txg_; }

 private:
  struct Freed {
    u64 txg;
    u8 dev;
    u32 blk, n;
  };
  Bytes encode_config(u64 txg, u64 nonce, const Bp& mos) const;
  void decode_config(const Uber& u, const std::vector<DiskP>& disks);
  void load_space();
  bool find_run(Dev& d, u32 n, int zone, u32& out);
  bool alloc(int k, int p, u32 cblk, u8 kind, bool may_share, std::vector<Col>& out);
  void mark(u8 dev, u32 blk, u32 n, bool acct);
  void free_extent(const Bp& b, bool acct);
  Bp place(Bp b, std::string_view stored, int max_k = kMaxData);
  void write_cols(const Bp& b, const std::vector<Bytes>& cols);
  bool dev_write(Dev& d, u32 at, std::string_view data);
  void flush_all();
  Bytes next_nonce();
  static u64 cache_key(const Bp& b);

  u64 txg_ = 0, nonce_ = 0;
  Bp mos_;
  Tree space_, reft_;
  std::unordered_map<u64, u32> refs_;  // only counts of two or more are stored
  std::set<u64> refs_dirty_;
  std::set<std::pair<u8, u32>> ag_dirty_;
  std::vector<Freed> freed_;
  std::multiset<u64> pins_;
  std::mutex pin_mu_, heal_mu_, err_mu_;
  std::condition_variable pin_cv_;
  Bytes key_, salt_;
  u64 nonce_salt_ = 0;
  u32 nonce_ctr_ = 0;
  u32 log_pos_ = 0, log_seq_ = 0;
  int forbidden_ = -1;
  Rng rng_;
};

}  // namespace strata
