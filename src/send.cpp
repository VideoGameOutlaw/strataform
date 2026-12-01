// Send and receive: a snapshot, or the difference between two, as a checksummed stream of
// key changes. Leaves of subtrees shared by both snapshots are never read.
#include <algorithm>
#include <utility>

#include "volume.hpp"

namespace strata {

namespace {
constexpr std::string_view kStreamMagic = "STRATASEND1";
constexpr size_t kExtentKey = 17;  // inode, type, record; longer keys continue that record
bool is_continuation(std::string_view k) { return k.size() > kExtentKey && u8(k[8]) == kRecExtent; }
enum Item : u8 { kEnd = 0, kPut = 1, kDel = 2, kData = 3 };

int tree_height(const Tree& t) {
  int h = 0;
  for (CNodeP n = t.top(); !n->leaf; n = t.child(n->e[0])) h++;
  return h;
}

// Collects the addresses of every node. Leaves are named by their parents, so only internal
// nodes are read; subtrees already in `known` are shared whole and need no visit.
void collect_nodes(Pool& p, const Bp& b, int height, const std::set<u64>* known, std::set<u64>& out) {
  out.insert(b.addr());
  if (height == 0 || (known && known->count(b.addr()))) return;
  for (auto& e : p.load_node(b)->e) collect_nodes(p, Bp::decode(e.val), height - 1, known, out);
}

// Feeds every (key, value) not below a node in `skip` to fn, in key order.
void scan_except(const Tree& t, const Bp& b, const CNodeP& n, const std::set<u64>& skip,
                 const std::function<void(const Bytes&, const Bytes&)>& fn) {
  if (skip.count(b.addr())) return;
  for (auto& e : n->e) {
    if (n->leaf) {
      fn(e.key, e.val);
      continue;
    }
    Bp c = Bp::decode(e.val);
    if (!skip.count(c.addr())) scan_except(t, c, t.child(e), skip, fn);
  }
}
}  // namespace

i64 Volume::send(const Bytes& from, const Bytes& snap, Bytes& out) {
  return guard([&]() -> i64 {
    auto lock = read_lock();
    Dataset& to = dataset(snap);
    if (!to.snapshot) throw Error(EINVAL, "only snapshots can be sent");
    Dataset* base = from.empty() ? nullptr : &dataset(from);
    if (base && (!base->snapshot || base->created > to.created))
      throw Error(EINVAL, "base must be an earlier snapshot");
    Writer w;
    w.raw(kStreamMagic);
    w.fix64(base ? base->guid : 0);
    w.fix64(to.guid);
    w.blob(to.name.substr(to.name.find('@') + 1));
    w.fix32(pool_->layout.record);
    for (u64 v : {to.next_ino, to.used_bytes, to.inodes}) w.var(v);

    std::set<u64> in_base, in_to;
    if (base) {
      collect_nodes(*pool_, base->tree.root(), tree_height(base->tree), nullptr, in_base);
      collect_nodes(*pool_, to.tree.root(), tree_height(to.tree), &in_base, in_to);
    }
    std::set<Bytes> sent;  // records already sent: one may own several keys
    auto put = [&](const Bytes& k, const Bytes& v) {
      if (leaf_pointers(k, v).empty()) {
        w.byte(kPut);
        w.blob(k);
        w.blob(v);
        return;
      }
      Bytes base = k.substr(0, kExtentKey), data;
      if (!sent.insert(base).second) return;
      auto e = extent(to, get_be(k, 0, 8), get_be(k, 9, 8));
      if (!e) throw Error(EIO, "extent: continuation without a start");
      for (auto& b : e->bps) data += *pool_->load_data(b);
      w.byte(kData);
      w.blob(base);
      w.blob(data);
    };
    if (!base) {
      to.tree.scan({}, [&](const Bytes& k, const Bytes& v) {
        put(k, v);
        return true;
      });
    } else {
      // What remains on each side after skipping shared nodes is small; merge it.
      std::map<Bytes, Bytes> old;
      scan_except(base->tree, base->tree.root(), base->tree.top(), in_to,
                  [&](const Bytes& k, const Bytes& v) { old[k] = v; });
      scan_except(to.tree, to.tree.root(), to.tree.top(), in_base, [&](const Bytes& k, const Bytes& v) {
        auto it = old.find(k);
        if (it == old.end() || it->second != v) put(k, v);
        if (it != old.end()) old.erase(it);
      });
      for (auto& [k, v] : old) {
        if (is_continuation(k)) {  // its record is shorter now, or deleted as a whole
          auto start = to.tree.get(k.substr(0, kExtentKey));
          if (start) put(k.substr(0, kExtentKey), *start);
          continue;
        }
        w.byte(kDel);
        w.blob(k);
      }
    }
    w.byte(kEnd);
    w.raw(blake2b(w.out, 32));
    out = std::move(w.out);
    return i64(out.size());
  });
}

// The stream is verified in full before anything changes, then applied in one transaction
// group: the target shows either the complete new snapshot or nothing.
i64 Volume::receive(std::string_view stream, const Bytes& name) {
  return mutate([&]() -> i64 {
    if (in_tx_) throw Error(EINVAL, "receive inside a transaction");
    if (stream.size() < kStreamMagic.size() + 32 || stream.substr(0, kStreamMagic.size()) != kStreamMagic)
      throw Error(EINVAL, "not a strataform stream");
    auto body = stream.substr(0, stream.size() - 32);
    if (blake2b(body, 32) != stream.substr(body.size())) throw Error(EBADMSG, "stream is damaged");
    Reader r(body);
    r.raw(kStreamMagic.size());
    u64 from = r.fix64(), guid = r.fix64();
    Bytes snap = r.blob();
    u32 record = r.fix32();
    u64 next_ino = r.var(), used = r.var(), inodes = r.var();
    if (record != pool_->layout.record) throw Error(EINVAL, "record sizes differ");
    if (!admit(stream.size(), false)) throw Error(ENOSPC, "no space left in pool");
    commit_locked();
    Dataset* head = find(name);
    Dataset* base = nullptr;
    if (from == 0) {
      if (head) throw Error(EEXIST, "target dataset exists");
      if (name.empty() || name.find('@') != name.npos) throw Error(EINVAL, "bad dataset name");
    } else {
      if (!head || head->snapshot) throw Error(ENOENT, "no such target dataset");
      for (auto& [id, d] : sets_)
        if (d->snapshot && d->origin == head->id && d->guid == from) base = d.get();
      if (!base) throw Error(ENOENT, "the base snapshot is not present");
      if (!base->tree.root().same(head->tree.root()))
        throw Error(EBUSY, "target was modified since the base snapshot");
      if (!head->open_count.empty()) throw Error(EBUSY, "target has open files");
    }
    if (find(name + "@" + snap)) throw Error(EEXIST, "snapshot exists");
    try {
      u64 birth = pool_->open_txg();
      if (!head) head = &new_dataset(name, false);
      Dataset& d = *head;
      // Extents go through set_extent, which releases what they replace. A stream carries their
      // bytes; a pointer in one would name a block of somebody else.
      auto replace = [&](const Bytes& k, const Bytes* v) {
        if (u8(k[8]) == kRecExtent) {
          if (k.size() != kExtentKey) throw Error(EINVAL, "bad stream key");
          std::optional<Extent> e;
          if (v) e = Extent::decode(*v);
          if (e && (!e->in_leaf || e->data.size() > 1024)) throw Error(EINVAL, "bad stream extent");
          set_extent(d, get_be(k, 0, 8), get_be(k, 9, 8), e ? &*e : nullptr);
        } else if (v) {
          d.tree.put(k, *v);
        } else {
          d.tree.del(k);
        }
      };
      for (u8 t = r.byte(); t != kEnd; t = r.byte()) {
        Bytes k = r.blob();
        if (k.size() < 9) throw Error(EINVAL, "bad stream key");
        if (t == kPut) {
          Bytes v = r.blob();
          replace(k, &v);
        } else if (t == kDel) {
          replace(k, nullptr);
        } else if (t == kData) {
          Bytes data = r.blob();
          if (k.size() != kExtentKey || u8(k[8]) != kRecExtent || data.size() > record)
            throw Error(EINVAL, "bad stream extent");
          Extent e = store_record(data, birth);
          set_extent(d, get_be(k, 0, 8), get_be(k, 9, 8), &e);
        } else {
          throw Error(EINVAL, "bad stream item");
        }
      }
      d.next_ino = next_ino, d.used_bytes = used, d.inodes = inodes;
      d.changed = true;
      d.tree.flush(birth);
      Dataset& s = new_dataset(name + "@" + snap, true);
      s.guid = guid;
      s.origin = d.id;
      s.next_ino = next_ino, s.used_bytes = used, s.inodes = inodes;
      s.tree.set_root(d.tree.root());
      pool_->ref(s.tree.root());
      commit_locked();
    } catch (...) {
      revert();  // nothing was published: fall back to the state before the stream
      throw;
    }
    return 0;
  });
}

}  // namespace strata
