// Adaptive replacement cache (Megiddo and Modha, 2003), byte-weighted and thread safe.
// T1 holds entries seen once, T2 entries seen again; ghost lists B1/B2 remember recent
// evictions from each and steer the target size of T1.
#pragma once
#include <algorithm>
#include <list>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>

#include "util.hpp"

namespace strata {

class Arc {
 public:
  explicit Arc(size_t capacity) : cap_(capacity) {}
  struct Stats {
    u64 hits = 0, misses = 0, evictions = 0;
    size_t bytes = 0, target = 0;
  };

  std::shared_ptr<const void> get(u64 key) {
    std::lock_guard lock(mu_);
    auto it = map_.find(key);
    if (it == map_.end() || it->second.list >= kB1) {
      stats_.misses++;
      return nullptr;
    }
    stats_.hits++;
    move(it->second, kT2);
    return it->second.it->value;
  }

  void put(u64 key, std::shared_ptr<const void> value, size_t bytes) {
    std::lock_guard lock(mu_);
    if (bytes > cap_) return;
    auto it = map_.find(key);
    if (it != map_.end()) {
      Ref& r = it->second;
      if (r.list == kB1) target_ = std::min(cap_, target_ + adapt(bytes, kB2, kB1));
      if (r.list == kB2) {
        size_t d = adapt(bytes, kB1, kB2);
        target_ = target_ > d ? target_ - d : 0;
      }
      size_[r.list] -= r.it->bytes;
      r.it->value = std::move(value);
      r.it->bytes = bytes;
      size_[r.list] += bytes;
      move(r, kT2);
    } else {
      lists_[kT1].push_front({key, std::move(value), bytes});
      size_[kT1] += bytes;
      map_[key] = {kT1, lists_[kT1].begin()};
    }
    trim();
  }

  void clear() {
    std::lock_guard lock(mu_);
    map_.clear();
    for (int i = 0; i < 4; i++) lists_[i].clear(), size_[i] = 0;
    target_ = 0;
  }

  Stats stats() const {
    std::lock_guard lock(mu_);
    Stats s = stats_;
    s.bytes = size_[kT1] + size_[kT2];
    s.target = target_;
    return s;
  }

 private:
  enum { kT1, kT2, kB1, kB2 };
  struct Entry {
    u64 key;
    std::shared_ptr<const void> value;
    size_t bytes;
  };
  using List = std::list<Entry>;
  struct Ref {
    int list;
    List::iterator it;
  };

  size_t adapt(size_t bytes, int num, int den) const {
    size_t d = std::max<size_t>(1, size_[den]);
    return std::max(bytes, size_t(double(bytes) * double(size_[num]) / double(d)));
  }
  void move(Ref& r, int to) {
    size_[r.list] -= r.it->bytes;
    size_[to] += r.it->bytes;
    lists_[to].splice(lists_[to].begin(), lists_[r.list], r.it);
    r.list = to;
  }
  void trim() {
    while (size_[kT1] + size_[kT2] > cap_) {
      bool from1 = !lists_[kT1].empty() && (size_[kT1] > target_ || lists_[kT2].empty());
      int from = from1 ? kT1 : kT2;
      Entry& e = lists_[from].back();
      e.value.reset();
      move(map_[e.key], from + 2);
      stats_.evictions++;
    }
    for (int g : {kB1, kB2})
      while (size_[g] > cap_) {
        Entry& e = lists_[g].back();
        size_[g] -= e.bytes;
        map_.erase(e.key);
        lists_[g].pop_back();
      }
  }

  mutable std::mutex mu_;
  size_t cap_, target_ = 0;
  size_t size_[4] = {};
  List lists_[4];
  std::unordered_map<u64, Ref> map_;
  Stats stats_;
};

}  // namespace strata
