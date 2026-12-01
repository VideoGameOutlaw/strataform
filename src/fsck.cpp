// Offline verification: recomputes every derived fact from first principles and compares.
#include <algorithm>
#include <utility>

#include "volume.hpp"

namespace strata {

namespace {
bool bit(const std::vector<u64>& v, u32 i) { return v[i / 64] >> (i % 64) & 1; }
}

FsckReport Volume::fsck(bool deep) {
  FsckReport r;
  auto problem = [&](const std::string& s) {
    if (r.problems.size() < 200) r.problems.push_back(s);
  };
  std::unique_lock lock(mu_, std::defer_lock);
  if (!owner()) lock.lock();
  if (!opt_.readonly && !poisoned_) {
    try {
      commit_locked();
    } catch (const Error& e) {
      problem(std::string("commit failed: ") + e.what());
      return r;
    }
  }
  if (opt_.readonly) {
    pool_->quiesce();
    load();  // verify what is committed, without the log replayed in memory
  }
  Pool& p = *pool_;
  std::vector<std::vector<u8>> claim;  // 0 free, 1 content, 2 accounting, per device block
  for (auto& d : p.devs) claim.emplace_back(d.blocks, 0);
  std::unordered_map<u64, u32> counts;
  std::unordered_map<u64, Bp> dedup;

  // Counts a pointer; returns true the first time its extent is reached.
  auto reach = [&](const Bp& b, u8 kind) {
    if (++counts[b.addr()] > 1) return false;
    r.extents++;
    for (auto& c : b.cols)
      for (u32 i = c.blk; i < c.blk + b.cblk; i++) {
        if (c.dev >= claim.size() || i >= claim[c.dev].size()) {
          problem("pointer outside any device");
          break;
        }
        if (claim[c.dev][i])
          problem("block " + std::to_string(c.dev) + ":" + std::to_string(i) + " claimed twice");
        claim[c.dev][i] = kind;
        r.live_blocks++;
      }
    if (b.kind == Bp::kData && (b.flags & Bp::kDedup)) dedup[b.addr()] = b;
    if (deep) {
      r.bad_columns += p.check_columns(b);
      try {
        p.read_block(b);  // hash, authentication and decompression, bypassing the cache
      } catch (const Error& e) {
        problem(std::string("unreadable extent: ") + e.what());
      }
    }
    return true;
  };

  // Structural walk of one B+tree: ordering, bounds, uniform depth, no empty nodes.
  std::function<int(const Bp&, u8, u8, const Bytes*, const Bytes*, bool, int)> walk =
      [&](const Bp& b, u8 tree, u8 kind, const Bytes* lo, const Bytes* hi, bool root, int depth) -> int {
    if (!reach(b, kind)) return -1;  // shared subtree already checked
    if (depth > 24) {
      problem("tree too deep");
      return -1;
    }
    CNodeP n;
    try {
      n = p.load_node(b);
    } catch (const Error& e) {
      problem(std::string("unreadable node: ") + e.what());
      return -1;
    }
    r.nodes++;
    if (n->tree != tree) problem("node belongs to another tree");
    if (n->e.empty()) problem(root ? "empty root node" : "empty node");
    if (root && !n->leaf && n->e.size() < 2) problem("root with a single child");
    if (!p.max_entries && n->bytes > p.node_cap) problem("node over capacity");
    int height = -1;
    for (size_t i = 0; i < n->e.size(); i++) {
      auto& e = n->e[i];
      if (i && !(n->e[i - 1].key < e.key)) problem("keys out of order");
      if (n->leaf || i) {
        if (lo && e.key < *lo) problem("key below its parent's bound");
        if (hi && !(e.key < *hi)) problem("key above its parent's bound");
      }
      if (!n->leaf) {
        const Bytes* clo = i ? &e.key : lo;
        const Bytes* chi = i + 1 < n->e.size() ? &n->e[i + 1].key : hi;
        int h = walk(Bp::decode(e.val), tree, kind, clo, chi, false, depth + 1);
        if (h >= 0) {
          if (height >= 0 && h != height) problem("leaves at different depths");
          height = h;
        }
      } else if (tree == Tree::kFs) {
        try {
          for (auto& x : leaf_pointers(e.key, e.val)) reach(x, 1);
        } catch (const Error& err) {
          problem(std::string("bad extent record: ") + err.what());
        }
      }
    }
    return n->leaf ? 0 : height < 0 ? -1 : height + 1;
  };

  try {
    if (!p.mos_root().null()) walk(p.mos_root(), Tree::kMos, 1, nullptr, nullptr, true, 0);
    for (auto& [id, d] : sets_)
      if (!d->tree.root().null()) walk(d->tree.root(), Tree::kFs, 1, nullptr, nullptr, true, 0);
    if (!p.space_root().null()) walk(p.space_root(), Tree::kSpace, 2, nullptr, nullptr, true, 0);
    if (!p.refs_root().null()) walk(p.refs_root(), Tree::kRefs, 2, nullptr, nullptr, true, 0);
  } catch (const Error& e) {
    problem(std::string("walk aborted: ") + e.what());
    return r;
  }

  // Reference counts and allocation maps must be exact.
  for (auto& [addr, n] : counts) {
    auto it = p.ref_table().find(addr);
    u32 have = it == p.ref_table().end() ? 1 : it->second;
    if (have != n)
      problem("extent " + std::to_string(addr >> 32) + ":" + std::to_string(addr & 0xffffffff) + " has " +
              std::to_string(n) + " references but the table says " + std::to_string(have));
  }
  for (auto& [addr, n] : p.ref_table())
    if (!counts.count(addr)) problem("reference count for an unreachable extent");
  for (size_t d = 0; d < p.devs.size(); d++) {
    if (!p.devs[d].member()) continue;
    for (u32 i = 0; i < p.devs[d].blocks; i++) {
      bool rec = bit(p.devs[d].live, i);
      if (rec && claim[d][i] != 1) {
        if (!r.leaked++) problem("leaked block " + std::to_string(d) + ":" + std::to_string(i));
      }
      if (!rec && claim[d][i] == 1) {
        if (!r.missing++) problem("block in use but marked free " + std::to_string(d) + ":" + std::to_string(i));
      }
    }
  }
  if (r.leaked > 1) problem(std::to_string(r.leaked) + " leaked blocks in total");
  if (r.missing > 1) problem(std::to_string(r.missing) + " in-use blocks marked free in total");

  // The deduplication table lists exactly the deduplicated extents.
  size_t entries = 0;
  mos_->scan("H", [&](const Bytes& k, const Bytes& v) {
    if (k[0] != 'H') return false;
    entries++;
    Bp b = Bp::decode(v);
    auto it = dedup.find(b.addr());
    if (it == dedup.end() || memcmp(b.hash.data(), k.data() + 1, 32) != 0)
      problem("stale deduplication entry");
    return true;
  });
  if (entries != dedup.size()) problem("deduplication table is incomplete");

  // File-level invariants, per dataset.
  for (auto& [id, dp] : sets_) {
    Dataset& d = *dp;
    std::map<u64, Inode> inodes;
    std::map<u64, u64> names, subdirs, entries_of;
    std::map<std::pair<u64, u64>, u64> by_cookie;
    std::set<u64> orphans;
    u64 bytes = 0, idx = 0, dirents = 0, ext_len = 0, ext_next = 0;
    auto bad = [&](u64 ino, const char* what) {
      problem(d.name + " inode " + std::to_string(ino) + ": " + what);
    };
    try {
      d.tree.scan({}, [&](const Bytes& k, const Bytes& v) {
        u64 ino = get_be(k, 0, 8);
        Reader rd(v);
        switch (u8(k.at(8))) {
          case kRecInode:
            inodes[ino] = Inode::decode(v);
            break;
          case kRecOrphan:
            orphans.insert(get_be(k, 9, 8));
            break;
          case kRecDirent: {
            u64 child = rd.var(), cookie = rd.var();
            u32 type = u32(rd.var());
            names[child]++;
            entries_of[ino]++;
            dirents++;
            if (type == kDir) subdirs[ino]++;
            by_cookie[{ino, cookie}] = child;
            if (get_be(k, 9, 4) != crc32c(std::string_view(k).substr(13))) bad(ino, "entry under wrong hash");
            break;
          }
          case kRecDirIdx: {
            idx++;
            auto it = by_cookie.find({ino, get_be(k, 9, 8)});
            if (it == by_cookie.end() || it->second != rd.var()) bad(ino, "index entry without a name entry");
            break;
          }
          case kRecXattr:
            break;
          case kRecExtent: {
            auto it = inodes.find(ino);
            if (it == inodes.end()) {
              bad(ino, "extent without an inode");
              break;
            }
            Extent e = Extent::decode(v);
            u64 part = k.size() == 17 ? 0 : u8(k.at(17)), rec = get_be(k, 9, 8);
            if (!part) ext_len = 0;
            if (k.size() > 18 || part != ext_next) bad(ino, "extent list is broken");
            ext_next = e.more ? part + 1 : 0;
            u64 len = ext_len += e.data.size();
            for (auto& b : e.bps) len = ext_len += b.len;
            if (len == 0 || len > p.layout.record) bad(ino, "extent has a bad length");
            if (rec * p.layout.record + len > it->second.size) bad(ino, "data beyond end of file");
            break;
          }
          default:
            bad(ino, "unknown record type");
        }
        return true;
      });
      if (idx != dirents) problem(d.name + ": directory index and names disagree");
      if (!inodes.count(1) || !inodes[1].dir()) problem(d.name + ": no root directory");
      for (auto& [ino, n] : inodes) {
        r.inodes++;
        u64 want = n.dir() ? (ino == 1 || names[ino] ? 2 + subdirs[ino] : 0) : names[ino];
        if (n.nlink != want) bad(ino, "wrong link count");
        if (ino >= d.next_ino) bad(ino, "number was never handed out");
        if (n.nlink == 0 && !orphans.count(ino)) bad(ino, "unreachable inode");
        if (n.dir() && n.size != entries_of[ino]) bad(ino, "wrong entry count");
        if (n.dir() && ino != 1 && names[ino] > 1) bad(ino, "directory with several names");
        if (n.reg()) bytes += n.size;
      }
      for (auto& [ino, cnt] : names)
        if (!inodes.count(ino)) bad(ino, "name points at a missing inode");
      // Every directory's parent chain reaches the root.
      for (auto& [ino, n] : inodes) {
        if (!n.dir() || n.nlink == 0) continue;
        u64 at = ino;
        int hops = 0;
        while (at != 1 && inodes.count(at) && hops++ < 5000) at = inodes[at].parent;
        if (at != 1) bad(ino, "directory is disconnected from the root");
      }
      if (bytes != d.used_bytes) problem(d.name + ": byte accounting is wrong");
      if (inodes.size() != d.inodes) problem(d.name + ": inode accounting is wrong");
    } catch (const Error& e) {
      problem(d.name + ": " + e.what());
    }
  }
  return r;
}

}  // namespace strata
