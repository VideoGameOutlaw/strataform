// The executable specification: a plain in-memory model of the visible file system, and a
// driver that runs the same text commands against a real volume. Tests run both in lockstep.
#pragma once
#include <map>
#include <utility>

#include "volume.hpp"

namespace strata {

const char* err_name(i64 code);  // "ENOENT" for -ENOENT, the number itself when >= 0
std::string err_text(i64 code);
Bytes pattern(u64 seed, u64 len);  // deterministic file content, same as spec/model.py
std::vector<std::string> split_words(const std::string& line);

// Commands (one per line). Results are short strings, identical for model and volume.
//   mkdir P | create P | rmdir P | unlink P | write P OFF LEN SEED | read P OFF LEN
//   trunc P LEN | punch P OFF LEN | rename A B FLAGS | link A B | symlink T P | readlink P
//   stat P | lstat P | ls P | setx P N V | getx P N | delx P N | listx P | chmod P OCT
//   reflink A B | open P SLOT | close SLOT | hwrite SLOT OFF LEN SEED | hread SLOT OFF LEN
//   quota BYTES INODES | snap N | dropsnap N | sdump N | dump | fsync | sync
//   defrag | trim | scrub | removedev SLOT   (no visible effect)
//   txbegin ... txcommit | txabort   (the block is executed at its last line)
class Model {
 public:
  explicit Model(u64 record) : record_(record) { reset(); }
  std::string exec(const std::string& line);
  Bytes dump() const { return dump_of(s_); }
  bool busy() const { return in_tx_ || !s_.slots.empty(); }  // open slots or a transaction
  Bytes state() const;  // dump plus every snapshot's dump

 private:
  struct MNode {
    u32 mode = 0;
    u64 nlink = 0, parent = 0, next_cookie = 1;
    Bytes data;  // file bytes or symlink target
    std::map<Bytes, std::pair<u64, u64>> entries;  // name -> (inode, cookie)
    std::map<u64, Bytes> order;                    // cookie -> name
    std::map<Bytes, Bytes> xattrs;
    bool dir() const { return (mode & kTypeMask) == kDir; }
    bool reg() const { return (mode & kTypeMask) == kReg; }
    bool lnk() const { return (mode & kTypeMask) == kLnk; }
  };
  struct State {
    std::map<u64, MNode> nodes;
    u64 next = 2, quota_bytes = 0, quota_inodes = 0;
    std::map<int, u64> slots;
    std::map<Bytes, Bytes> snaps;  // name -> dump at snapshot time
  };
  struct Where {
    u64 dir, ino;
    Bytes name;
  };
  void reset();
  std::string run(const std::vector<std::string>& w);
  Where find(const Bytes& path, bool follow, bool parent) const;
  MNode& node(u64 ino) { return s_.nodes.at(ino); }
  u64 used() const;
  void grow(u64 bytes, u64 inodes);
  u64 make(const Where& w, u32 mode, const Bytes& target);
  void add(u64 dir, const Bytes& name, u64 ino);
  void remove(u64 dir, const Bytes& name);
  void release(u64 ino);
  std::string put(u64 ino, u64 off, const Bytes& data);
  std::string get(u64 ino, u64 off, u64 len) const;
  Bytes dump_of(const State& s) const;
  std::string stat_text(u64 ino) const;

  u64 record_;
  State s_;
  bool in_tx_ = false, running_tx_ = false;
  std::vector<std::string> tx_;
};

class Driver {
 public:
  explicit Driver(Volume& v) : v_(&v) {}
  std::string exec(const std::string& line);
  Bytes state();

 private:
  std::string run(const std::vector<std::string>& w);
  Volume* v_;
  std::map<int, i64> slots_;
  bool in_tx_ = false;
  std::vector<std::string> tx_;
};

// Random command generator biased towards collisions, renames and reuse.
std::string random_command(Rng& rng, bool& in_tx, bool crash_safe);

}  // namespace strata
