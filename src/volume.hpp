// The file system proper: datasets, inodes, directories, the POSIX-like API and transactions.
#pragma once
#include <deque>
#include <shared_mutex>
#include <thread>
#include <condition_variable>
#include <utility>

#include "pool.hpp"

namespace strata {

enum FileType : u32 { kTypeMask = 0170000, kDir = 0040000, kReg = 0100000, kLnk = 0120000 };
enum OpenFlags { kRead = 1, kWrite = 2, kCreate = 4, kExcl = 8, kTrunc = 16, kAppend = 32, kNoFollow = 64 };
enum RenameFlags { kNoReplace = 1, kExchange = 2 };
enum Whence { kSeekData = 3, kSeekHole = 4 };

struct Inode {
  u32 mode = 0;
  u64 nlink = 0, size = 0, parent = 0, next_cookie = 1, mtime = 0, ctime = 0;
  Bytes encode() const;
  static Inode decode(std::string_view s);
  bool dir() const { return (mode & kTypeMask) == kDir; }
  bool reg() const { return (mode & kTypeMask) == kReg; }
  bool lnk() const { return (mode & kTypeMask) == kLnk; }
};
struct Stat {
  u64 ino = 0, nlink = 0, size = 0, mtime = 0, ctime = 0;
  u32 mode = 0;
};
struct DirEntry {
  u64 cookie, ino;
  u32 type;
  Bytes name;
};

// Key layout inside a filesystem tree: inode number (8, big endian), record type, remainder.
enum RecType : u8 { kRecInode = 0x10, kRecDirent = 0x20, kRecDirIdx = 0x28, kRecXattr = 0x30,
                    kRecExtent = 0x40, kRecOrphan = 0x70 };
Bytes fs_key(u64 ino, u8 type, std::string_view rest = {});
Bytes fs_key(u64 ino, u8 type, u64 n);

// Extent records: either bytes stored in the leaf, or block pointers covering the record. A list
// of pointers too long for one tree entry goes on under the same key followed by 1, 2, ...
struct Extent {
  bool in_leaf = false, more = false;  // more: the next key continues the list
  Bytes data;
  std::vector<Bp> bps;
  Bytes encode() const;
  static Extent decode(std::string_view s);
};

struct Dataset {
  u64 id = 0, guid = 0, origin = 0, created = 0;
  Bytes name;
  bool snapshot = false, hidden = false;
  u64 next_ino = 2, quota_bytes = 0, quota_inodes = 0, used_bytes = 0, inodes = 0;
  Tree tree;
  std::map<std::pair<u64, u64>, std::shared_ptr<Bytes>> dirty;  // (inode, record) -> buffer
  std::map<u64, u32> open_count;
  bool changed = false;
  explicit Dataset(Pool* p) : tree(p, Tree::kFs) {}
  Bytes encode() const;
  static std::unique_ptr<Dataset> decode(Pool* p, u64 id, std::string_view s);
};

// A logged, replayable change. Live calls and crash recovery run the same code.
struct Op {
  enum Code : u8 { kCreate = 1, kLink, kUnlink, kRename, kWriteData, kTruncate, kPunch, kSetXattr,
                   kDelXattr, kChmod, kCloneRange, kReap, kQuota, kLast };
  u8 code = 0;
  u64 ds = 0, a = 0, b = 0, off = 0, len = 0, aux = 0, time = 0;
  Bytes s, t;
  void encode(Writer& w) const;
  static Op decode(Reader& r);
};

struct FsckReport {
  std::vector<std::string> problems;
  u64 nodes = 0, extents = 0, inodes = 0, bad_columns = 0, live_blocks = 0, leaked = 0, missing = 0;
  bool clean() const { return problems.empty(); }
};
struct ScrubReport {
  u64 extents = 0, bad_columns = 0, healed = 0, unrecoverable = 0;
};

class Volume {
 public:
  Volume(std::vector<DiskP> disks, const OpenOptions& o);
  ~Volume();
  Volume(const Volume&) = delete;
  Volume& operator=(const Volume&) = delete;

  // --- files. Every call returns a negative errno on failure.
  i64 open(const Bytes& ds, const Bytes& path, int flags, u32 mode = 0644);
  i64 close(i64 fd);
  i64 read(i64 fd, void* buf, u64 n);
  i64 write(i64 fd, std::string_view data);
  i64 pread(i64 fd, void* buf, u64 n, u64 off);
  i64 pwrite(i64 fd, std::string_view data, u64 off);
  i64 seek(i64 fd, i64 off, int whence);  // SEEK_SET/CUR/END 0..2, kSeekData, kSeekHole
  i64 ftruncate(i64 fd, u64 len);
  i64 punch(i64 fd, u64 off, u64 len);
  i64 reflink(i64 src, u64 soff, i64 dst, u64 doff, u64 len);  // record-aligned, or to EOF
  i64 fstat(i64 fd, Stat& st);
  i64 fsync(i64 fd);
  i64 fdatasync(i64 fd) { return fsync(fd); }
  i64 stat(const Bytes& ds, const Bytes& path, Stat& st, bool follow = true);
  i64 truncate(const Bytes& ds, const Bytes& path, u64 len);
  i64 mkdir(const Bytes& ds, const Bytes& path, u32 mode = 0755);
  i64 rmdir(const Bytes& ds, const Bytes& path);
  i64 unlink(const Bytes& ds, const Bytes& path);
  i64 link(const Bytes& ds, const Bytes& from, const Bytes& to);
  i64 symlink(const Bytes& ds, const Bytes& target, const Bytes& path);
  i64 readlink(const Bytes& ds, const Bytes& path, Bytes& out);
  i64 rename(const Bytes& ds, const Bytes& from, const Bytes& to, int flags = 0);
  i64 chmod(const Bytes& ds, const Bytes& path, u32 mode);
  // Entries with cookie > `after`, oldest first: an entry that exists for the whole listing
  // is returned exactly once no matter what is added or removed meanwhile.
  i64 readdir(const Bytes& ds, const Bytes& path, u64 after, size_t max, std::vector<DirEntry>& out);
  i64 setxattr(const Bytes& ds, const Bytes& path, const Bytes& name, const Bytes& val, int flags = 0);
  i64 getxattr(const Bytes& ds, const Bytes& path, const Bytes& name, Bytes& out);
  i64 removexattr(const Bytes& ds, const Bytes& path, const Bytes& name);
  i64 listxattr(const Bytes& ds, const Bytes& path, std::vector<Bytes>& out);
  i64 sync();  // make everything durable (full commit)

  // Runs `fn` with the volume locked; every change inside becomes durable together or not at
  // all. If `fn` returns false (or throws) all of its changes are undone.
  i64 transact(const std::function<bool()>& fn);

  // --- datasets
  i64 snapshot(const Bytes& ds, const Bytes& name);  // creates ds@name
  i64 clone(const Bytes& snap, const Bytes& name);
  i64 destroy(const Bytes& name);
  i64 set_quota(const Bytes& ds, u64 bytes, u64 inodes);
  std::vector<Bytes> list();
  // Streams: `from` empty for a full stream, else an earlier snapshot of the same history.
  i64 send(const Bytes& from, const Bytes& snap, Bytes& out);
  i64 receive(std::string_view stream, const Bytes& name);  // name: new dataset or existing head
  // A canonical text listing of a dataset: equal text means equal visible state.
  Bytes dump(const Bytes& ds);

  // --- maintenance
  ScrubReport scrub();
  i64 resilver();  // swaps in hot spares, rebuilds every stale slot; returns extents examined
  i64 add_device(DiskP d, bool spare);
  i64 replace(int slot, int spare);
  i64 remove_device(int slot);
  i64 grow(int slot);
  i64 defrag();  // rewrites fragmented data contiguously without breaking sharing
  i64 trim();
  FsckReport fsck(bool deep = true);
  u64 fragments();  // discontiguities between consecutive records of live files

  // Closes without committing, as a process crash would.
  void abandon();
  Pool& pool() { return *pool_; }
  const std::vector<DiskP>& disks() const { return disks_; }
  std::function<u64()> clock;
  bool suspended() const { return poisoned_; }
  Dataset* find(const Bytes& name);
  void for_each_extent(const std::function<void(const Bp&)>& fn);

 private:
  struct Handle {
    u64 ds, ino;
    int flags;
    u64 pos = 0, last_end = 0, streak = 0;
    std::mutex mu;
    Handle(u64 d, u64 i, int f) : ds(d), ino(i), flags(f) {}
  };
  using HandleP = std::shared_ptr<Handle>;
  template <class F>
  i64 guard(F&& f) const {
    try {
      return f();
    } catch (const Error& e) {
      return -i64(e.code);
    }
  }
  // Takes the writer lock (unless this thread is inside transact), runs f, then throttles.
  template <class F>
  i64 mutate(F&& f) {
    return guard([&]() -> i64 {
      std::unique_lock lock(mu_, std::defer_lock);
      if (!owner()) lock.lock();
      check_writable();
      i64 r = f();
      throttle();
      return r;
    });
  }
  void restore_handles(const std::map<u64, u64>& first_new);
  void revert();
  void check_writable() const;
  void throttle();
  bool admit(u64 new_bytes, bool freeing);
  void load();
  void replay();
  void purge_orphans();
  void commit_locked();
  void save(Dataset& d);
  Dataset& dataset(const Bytes& name);
  Dataset& dataset(u64 id);
  Dataset& writable(u64 id);
  HandleP handle(i64 fd);
  bool owner() const { return tx_owner_.load() == std::this_thread::get_id(); }
  std::shared_lock<std::shared_mutex> read_lock() const;

  // --- operations (volume_ops.cpp)
  i64 run(Op op);   // execute and log
  i64 exec(const Op& op);
  i64 do_create(Dataset& d, const Op& op);
  i64 do_link(Dataset& d, const Op& op);
  i64 do_unlink(Dataset& d, const Op& op);
  i64 do_rename(Dataset& d, const Op& op);
  i64 do_write(Dataset& d, const Op& op);
  i64 do_truncate(Dataset& d, u64 ino, u64 len, u64 time);
  i64 do_punch(Dataset& d, const Op& op);
  i64 do_clone_range(Dataset& d, const Op& op);
  void reap(Dataset& d, u64 ino);
  std::optional<Inode> find_inode(const Dataset& d, u64 ino) const;
  Inode inode(const Dataset& d, u64 ino) const;
  void put_inode(Dataset& d, u64 ino, const Inode& n);
  struct Found {
    u64 ino = 0, cookie = 0;
    u32 type = 0;
  };
  std::optional<Found> lookup(const Dataset& d, u64 dir, std::string_view name) const;
  void add_entry(Dataset& d, u64 dir, Inode& di, std::string_view name, u64 ino, u32 type);
  void remove_entry(Dataset& d, u64 dir, std::string_view name, u64 cookie);
  bool dir_empty(const Dataset& d, u64 dir) const;
  void drop_link(Dataset& d, u64 ino, u64 time, bool keep_open);
  Bytes& dirty_record(Dataset& d, u64 ino, u64 rec, bool overwrite);
  Bytes read_record(const Dataset& d, u64 ino, u64 rec);
  std::optional<Extent> extent(const Dataset& d, u64 ino, u64 rec) const;
  size_t put_extent(Dataset& d, u64 ino, u64 rec, const Extent& e);
  void set_extent(Dataset& d, u64 ino, u64 rec, const Extent* e);
  void drop_extents(Dataset& d, u64 ino, u64 from, u64 to);
  void flush_data(Dataset& d);
  Extent store_record(std::string_view data, u64 birth);
  void store_piece(std::string_view data, u64 birth, std::vector<Bp>& out);
  void charge(Dataset& d, i64 bytes, i64 inodes, bool check);

  struct Resolved {
    u64 dir = 0, ino = 0;
    Bytes name;
  };
  Resolved resolve(const Dataset& d, const Bytes& path, bool follow_last, bool want_parent) const;
  Bytes read_symlink(const Dataset& d, u64 ino) const;
  i64 read_at(Handle& h, void* buf, u64 n, u64 off);
  void prefetch(const Dataset& d, Handle& h, u64 off, u64 n, u64 size);
  void prefetch_loop();

  // --- sharing-aware rewriting (maint.cpp)
  struct Moved {
    Bp old, now;
  };
  using Memo = std::unordered_map<u64, Moved>;
  Bp rewrite_tree(const Bp& b, const std::function<bool(const Bp&)>& move, Memo& memo);
  Bp move_extent(const Bp& b, Memo& memo);
  void rewrite_all(const std::function<bool(const Bp&)>& move, bool everything);
  void drop_tree(const Bp& b);
  void walk_tree(const Bp& b, std::set<u64>& seen, const std::function<void(const Bp&)>& fn);
  Dataset& new_dataset(const Bytes& name, bool snapshot);

  std::vector<DiskP> disks_;
  OpenOptions opt_;
  std::unique_ptr<Pool> pool_;
  std::unique_ptr<Tree> mos_;
  std::map<u64, std::unique_ptr<Dataset>> sets_;
  u64 next_ds_ = 1;
  std::map<i64, HandleP> handles_;
  i64 next_fd_ = 3;
  mutable std::shared_mutex mu_;
  std::mutex handle_mu_;
  std::vector<Bytes> pending_;  // encoded op groups since the last commit, oldest first
  size_t logged_ = 0;           // how many of them are already in the on-disk log
  size_t pending_bytes_ = 0, dirty_bytes_ = 0;
  Writer tx_;                   // group under construction
  bool in_tx_ = false, replaying_ = false, poisoned_ = false, abandoned_ = false;
  std::atomic<std::thread::id> tx_owner_{};

  std::thread prefetcher_;
  std::mutex pf_mu_;
  std::condition_variable pf_cv_;
  std::deque<std::pair<std::vector<Bp>, u64>> pf_queue_;
  bool pf_stop_ = false;
};

}  // namespace strata
