#include "btree.hpp"

#include <algorithm>
#include <utility>

#include "pool.hpp"

namespace strata {

namespace {
constexpr u32 kNodeMagic = 0x444f4e53;  // "SNOD"
}

void Node::recount() {
  bytes = 0;
  for (auto& x : e) bytes += cost(x, leaf);
}

// magic, crc32c of everything after it, leaf flag, tree kind, birth, entry count, entries.
Bytes Node::encode(u64 birth) const {
  Writer w;
  w.byte(leaf);
  w.byte(tree);
  w.fix64(birth);
  w.var(e.size());
  for (auto& x : e) {
    w.blob(x.key);
    w.blob(x.val);
  }
  Writer h;
  h.fix32(kNodeMagic);
  h.fix32(crc32c(w.out));
  h.fix32(u32(w.out.size()));
  h.raw(w.out);
  return h.out;
}

Node Node::decode(std::string_view data, u64* birth) {
  Reader h(data);
  if (h.fix32() != kNodeMagic) throw Error(EIO, "node: bad magic");
  u32 crc = h.fix32(), len = h.fix32();
  auto body = h.raw(len);
  if (crc32c(body) != crc) throw Error(EIO, "node: bad checksum");
  Reader r(body);
  Node n;
  n.leaf = r.byte();
  n.tree = r.byte();
  u64 b = r.fix64();
  if (birth) *birth = b;
  u64 count = r.var();
  if (count > body.size() || (!n.leaf && !count)) throw Error(EIO, "node: bad count");
  n.e.reserve(size_t(count));
  for (u64 i = 0; i < count; i++) {
    Entry x;
    x.key = r.blob();
    x.val = r.blob();
    n.e.push_back(std::move(x));
  }
  n.recount();
  return n;
}

size_t Node::lower_bound(std::string_view key) const {
  return size_t(std::lower_bound(e.begin(), e.end(), key,
                                 [](const Entry& a, std::string_view k) { return a.key < k; }) -
                e.begin());
}

size_t Node::find(std::string_view key) const {
  size_t i = size_t(std::upper_bound(e.begin(), e.end(), key,
                                     [](std::string_view k, const Entry& a) { return k < a.key; }) -
                    e.begin());
  return i ? i - 1 : 0;
}

CNodeP Tree::top() const {
  if (droot_) return droot_;
  return root_.null() ? nullptr : pool_->load_node(root_);
}

CNodeP Tree::child(const Entry& e) const {
  if (e.child) return e.child;
  return pool_->load_node(Bp::decode(e.val));
}

std::optional<Bytes> Tree::get(std::string_view key) const {
  CNodeP n = top();
  if (!n) return std::nullopt;
  while (!n->leaf) n = child(n->e.at(n->find(key)));
  size_t i = n->lower_bound(key);
  if (i < n->e.size() && n->e[i].key == key) return n->e[i].val;
  return std::nullopt;
}

// Takes a private copy of a committed node and gives up this tree's claim on the original.
NodeP Tree::own(const Bp& b) {
  CNodeP src = pool_->load_node(b);
  auto n = std::make_shared<Node>(*src);
  pool_->release_for_cow(b, *src);
  pool_->dirty_nodes++;
  return n;
}

NodeP Tree::own_child(Entry& e) {
  if (!e.child) {
    e.child = own(Bp::decode(e.val));
    e.val.clear();
  }
  return e.child;
}

NodeP Tree::own_root() {
  if (!droot_) {
    if (root_.null()) {
      droot_ = std::make_shared<Node>();
      droot_->tree = kind_;
      pool_->dirty_nodes++;
    } else {
      droot_ = own(root_);
      root_ = {};
    }
  }
  return droot_;
}

bool Tree::too_big(const Node& n) const {
  if (pool_->max_entries) return n.e.size() > pool_->max_entries;
  return n.bytes > pool_->node_cap;
}

std::optional<Tree::Split> Tree::insert(Node& n, std::string_view key, std::string_view val) {
  if (n.leaf) {
    size_t i = n.lower_bound(key);
    if (i < n.e.size() && n.e[i].key == key) {
      n.bytes -= n.e[i].val.size();
      n.e[i].val = Bytes(val);
      n.bytes += val.size();
    } else {
      Entry x{Bytes(key), Bytes(val), nullptr};
      n.bytes += Node::cost(x, true);
      n.e.insert(n.e.begin() + long(i), std::move(x));
    }
  } else {
    size_t i = n.find(key);
    if (key < n.e[i].key) {  // a new minimum: keep the first entry a true lower bound
      n.bytes += key.size() - n.e[i].key.size();
      n.e[i].key = Bytes(key);
    }
    NodeP c = own_child(n.e[i]);
    if (auto s = insert(*c, key, val)) {
      Entry x{std::move(s->key), {}, std::move(s->right)};
      n.bytes += Node::cost(x, false);
      n.e.insert(n.e.begin() + long(i) + 1, std::move(x));
    }
  }
  if (!too_big(n)) return std::nullopt;
  // Split at the byte midpoint; appends at the far right keep the left node nearly full.
  size_t cut = 0;
  if (pool_->max_entries) {
    cut = n.e.size() / 2;
  } else {
    bool append = n.leaf && n.e.back().key == key;
    size_t want = append ? n.bytes * 9 / 10 : n.bytes / 2, acc = 0;
    while (cut + 1 < n.e.size() && (acc += Node::cost(n.e[cut], n.leaf)) < want) cut++;
    cut = std::max<size_t>(1, cut);
  }
  auto right = std::make_shared<Node>();
  right->leaf = n.leaf;
  right->tree = n.tree;
  right->e.assign(std::make_move_iterator(n.e.begin() + long(cut)), std::make_move_iterator(n.e.end()));
  n.e.resize(cut);
  n.recount();
  right->recount();
  pool_->dirty_nodes++;
  return Split{right->e[0].key, right};
}

void Tree::put(std::string_view key, std::string_view val) {
  if (key.size() + val.size() > pool_->node_cap / 2) throw Error(E2BIG, "tree entry too large");
  NodeP r = own_root();
  if (auto s = insert(*r, key, val)) {
    auto top = std::make_shared<Node>();
    top->leaf = false;
    top->tree = kind_;
    top->e.push_back({r->e[0].key, {}, r});
    top->e.push_back({s->key, {}, s->right});
    top->recount();
    droot_ = top;
    pool_->dirty_nodes++;
  }
}

// Merges child i with a neighbour when together they fit comfortably in one node.
void Tree::rebalance(Node& n, size_t i) {
  NodeP c = n.e[i].child;
  bool small = pool_->max_entries ? c->e.size() < pool_->max_entries / 2 : c->bytes < pool_->node_cap / 4;
  if (n.e.size() == 1 && c->e.empty()) n.e.clear(), n.recount();
  if (!small || n.e.size() < 2) return;
  size_t l = i ? i - 1 : i;
  NodeP a, b;
  auto fits = [&](const Node& x, const Node& y) {
    return pool_->max_entries ? x.e.size() + y.e.size() <= pool_->max_entries
                              : x.bytes + y.bytes <= pool_->node_cap * 3 / 4;
  };
  if (!fits(*child(n.e[l]), *child(n.e[l + 1]))) {
    if (!c->e.empty()) return;
    n.e.erase(n.e.begin() + long(i));  // an empty child cannot stay
    n.recount();
    return;
  }
  a = own_child(n.e[l]);
  b = own_child(n.e[l + 1]);
  // The right node's lower bound may be below its first key; internal nodes keep it.
  if (!b->leaf && !b->e.empty()) b->e[0].key = n.e[l + 1].key;
  for (auto& x : b->e) a->e.push_back(std::move(x));
  a->recount();
  n.e.erase(n.e.begin() + long(l) + 1);
  n.recount();
}

bool Tree::erase(Node& n, std::string_view key) {
  if (n.leaf) {
    size_t i = n.lower_bound(key);
    if (i >= n.e.size() || n.e[i].key != key) return false;
    n.bytes -= Node::cost(n.e[i], true);
    n.e.erase(n.e.begin() + long(i));
    return true;
  }
  size_t i = n.find(key);
  NodeP c = own_child(n.e[i]);
  if (!erase(*c, key)) return false;
  rebalance(n, i);
  return true;
}

bool Tree::del(std::string_view key) {
  if (!get(key)) return false;  // do not copy a path for nothing
  NodeP r = own_root();
  erase(*r, key);
  while (!droot_->leaf && droot_->e.size() == 1) {
    NodeP c = own_child(droot_->e[0]);
    droot_ = c;
  }
  if (droot_->e.empty()) droot_ = nullptr, root_ = {};
  return true;
}

bool Tree::scan_node(const Node& n, std::string_view from, bool& started,
                     const std::function<bool(const Bytes&, const Bytes&)>& fn) const {
  if (n.leaf) {
    for (size_t i = started ? 0 : n.lower_bound(from); i < n.e.size(); i++)
      if (!fn(n.e[i].key, n.e[i].val)) return false;
    started = true;
    return true;
  }
  for (size_t i = started ? 0 : n.find(from); i < n.e.size(); i++)
    if (!scan_node(*child(n.e[i]), from, started, fn)) return false;
  return true;
}

void Tree::scan(std::string_view from,
                const std::function<bool(const Bytes&, const Bytes&)>& fn) const {
  bool started = false;
  if (CNodeP n = top()) scan_node(*n, from, started, fn);
}

Bp Tree::write(Node& n, u64 birth) {
  if (!n.leaf)
    for (auto& x : n.e)
      if (x.child) {
        x.val = write(*x.child, birth).encode();
        x.child = nullptr;
      }
  return pool_->write_node(n, birth, acct());
}

Bp Tree::flush(u64 birth) {
  if (droot_) {
    root_ = write(*droot_, birth);
    droot_ = nullptr;
  }
  return root_;
}

void Tree::own_all(Node& n) {
  if (n.leaf) return;
  for (auto& x : n.e) own_all(*own_child(x));
}

void Tree::own_all() {
  if (root_.null() && !droot_) return;
  own_all(*own_root());
}

}  // namespace strata
