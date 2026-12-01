// Copy-on-write B+tree over byte-string keys. Changes stay in memory as private nodes until
// flush() writes them bottom-up; nothing reachable from a committed root is ever overwritten.
#pragma once
#include <functional>
#include <memory>
#include <optional>
#include <utility>

#include "bp.hpp"

namespace strata {

class Pool;
struct Node;
using NodeP = std::shared_ptr<Node>;
using CNodeP = std::shared_ptr<const Node>;

struct Entry {
  Bytes key;    // leaf: the key. internal: lower bound of the child
  Bytes val;    // leaf: the value. internal: encoded Bp of a clean child
  NodeP child;  // internal: a private, dirty child (val is then empty)
};

struct Node {
  bool leaf = true;
  u8 tree = 0;  // owning tree kind, kept on disk for salvage
  std::vector<Entry> e;
  size_t bytes = 0;

  static size_t cost(const Entry& x, bool leaf) { return x.key.size() + 8 + (leaf ? x.val.size() : 140); }
  void recount();
  Bytes encode(u64 birth) const;
  static Node decode(std::string_view data, u64* birth = nullptr);
  size_t find(std::string_view key) const;        // internal: child index covering key
  size_t lower_bound(std::string_view key) const; // leaf: first entry >= key
};

class Tree {
 public:
  enum Kind : u8 { kFs = 1, kMos = 2, kSpace = 3, kRefs = 4 };
  Tree(Pool* pool, u8 kind, Bp root = {}) : pool_(pool), kind_(kind), root_(std::move(root)) {}

  std::optional<Bytes> get(std::string_view key) const;
  void put(std::string_view key, std::string_view val);
  bool del(std::string_view key);
  // Visits entries with key >= from in order until the callback returns false.
  void scan(std::string_view from, const std::function<bool(const Bytes&, const Bytes&)>& fn) const;
  Bp flush(u64 birth);  // writes dirty nodes; returns the new root
  bool dirty() const { return bool(droot_); }
  const Bp& root() const { return root_; }
  void set_root(const Bp& b) { root_ = b, droot_ = nullptr; }
  void own_all();  // make every node dirty, so the next flush relocates the tree
  // For tests, traces and fsck: the committed or dirty root as a node (null when empty).
  CNodeP top() const;
  CNodeP child(const Entry& e) const;
  bool acct() const { return kind_ == kSpace || kind_ == kRefs; }

 private:
  struct Split {
    Bytes key;
    NodeP right;
  };
  NodeP own(const Bp& b);
  NodeP own_child(Entry& e);
  NodeP own_root();
  std::optional<Split> insert(Node& n, std::string_view key, std::string_view val);
  bool erase(Node& n, std::string_view key);
  void rebalance(Node& n, size_t i);
  bool too_big(const Node& n) const;
  Bp write(Node& n, u64 birth);
  bool scan_node(const Node& n, std::string_view from, bool& started,
                 const std::function<bool(const Bytes&, const Bytes&)>& fn) const;
  void own_all(Node& n);

  Pool* pool_;
  u8 kind_;
  Bp root_;
  NodeP droot_;
};

// Extent records in filesystem trees hold lists of block pointers; see fs_format.hpp.
std::vector<Bp> leaf_pointers(std::string_view key, std::string_view val);

}  // namespace strata
