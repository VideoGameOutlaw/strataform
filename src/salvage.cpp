#include "salvage.hpp"

#include <algorithm>
#include <exception>
#include <utility>

namespace strata {

namespace {
using Records = std::map<Bytes, std::pair<u64, Bytes>>;  // key -> (birth, value)

void take(Records& recs, const Node& n, u64 birth) {
  for (auto& e : n.e) {
    auto& slot = recs[e.key];
    if (birth >= slot.first) slot = {birth, e.val};
  }
}

// Walks a tree, stepping over anything unreadable.
void gather(Pool& p, const Bp& b, Records& recs, int depth, bool& complete) {
  if (b.null() || depth > 24) return;
  try {
    CNodeP n = p.load_node(b);
    if (n->leaf) {
      take(recs, *n, b.birth);
      return;
    }
    for (auto& e : n->e) gather(p, Bp::decode(e.val), recs, depth + 1, complete);
  } catch (const Error&) {
    complete = false;
  }
}

// Finds B+tree leaves by their header, anywhere on any device.
u64 scan_leaves(const std::vector<DiskP>& disks, Records& recs) {
  u64 found = 0;
  for (auto& d : disks)
    for (u32 i = kLogStart; i < d->blocks(); i++) {
      Bytes b(2 * kBlock, 0);
      try {
        d->read(i, std::min<u32>(2, d->blocks() - i), b.data());
        if (load32(b.data()) != 0x444f4e53) continue;
        u64 birth = 0;
        Node n = Node::decode(b, &birth);
        if (!n.leaf || n.tree != Tree::kFs) continue;
        found++;
        take(recs, n, birth);
      } catch (const Error&) {
      }
    }
  return found;
}

// Without a configuration nothing says which image is which slot. Every column carries its own
// checksum, so each slot goes to the image on which most of its columns verify.
std::vector<Dev> match_slots(const std::vector<DiskP>& disks, const Records& recs) {
  std::map<size_t, std::vector<u64>> votes;
  std::map<size_t, int> sampled;
  for (auto& [k, v] : recs) {
    std::vector<Bp> bps;
    try {
      bps = leaf_pointers(k, v.second);
    } catch (const Error&) {
      continue;
    }
    for (auto& b : bps)
      for (auto& c : b.cols) {
        if (sampled[c.dev]++ > 64) continue;
        auto& row = votes[c.dev];
        row.resize(disks.size());
        Bytes buf(size_t(b.cblk) * kBlock, 0);
        for (size_t d = 0; d < disks.size(); d++) {
          try {
            disks[d]->read(c.blk, b.cblk, buf.data());
            row[d] += crc32c(buf) == c.crc;
          } catch (const Error&) {
          }
        }
      }
  }
  std::vector<Dev> devs(votes.empty() ? disks.size() : std::max(disks.size(), votes.rbegin()->first + 1));
  for (size_t s = 0; s < devs.size(); s++) {
    auto it = votes.find(s);
    if (it == votes.end()) continue;
    size_t best = size_t(std::max_element(it->second.begin(), it->second.end()) - it->second.begin());
    if (!it->second[best]) continue;
    devs[s].disk = disks[best];
    devs[s].blocks = disks[best]->blocks();
  }
  return devs;
}

void restore(Pool& p, const Records& recs, SalvageReport& rep,
             const std::function<void(const SalvagedFile&)>& emit) {
  std::map<u64, Inode> inodes;
  std::map<u64, std::vector<std::pair<Bytes, u64>>> dirs;
  std::map<u64, std::map<u64, std::vector<Bytes>>> extents;  // a long record has several entries
  std::set<u64> named;
  for (auto& [k, v] : recs) {
    try {
      u64 ino = get_be(k, 0, 8);
      Reader r(v.second);
      switch (u8(k.at(8))) {
        case kRecInode:
          inodes[ino] = Inode::decode(v.second);
          break;
        case kRecDirIdx: {
          u64 child = r.var();
          r.var();
          dirs[ino].push_back({Bytes(r.raw(r.left())), child});
          named.insert(child);
          break;
        }
        case kRecExtent:
          extents[ino][get_be(k, 9, 8)].push_back(v.second);
          break;
        default:
          break;
      }
    } catch (const std::exception&) {
    }
  }
  std::set<u64> seen;
  std::function<void(u64, const Bytes&)> walk = [&](u64 ino, const Bytes& path) {
    auto it = inodes.find(ino);
    if (it == inodes.end()) return;
    const Inode& n = it->second;
    SalvagedFile f;
    f.path = path;
    f.mode = n.mode;
    if (n.dir()) {
      if (!seen.insert(ino).second) return;
      rep.dirs++;
      emit(f);
      for (auto& [name, child] : dirs[ino]) {
        if (name.empty() || name == "." || name == ".." || name.find('/') != name.npos) continue;
        walk(child, path + "/" + name);
      }
      return;
    }
    u64 size = std::min<u64>(n.size, 1ull << 30), rs = p.layout.record;
    f.damaged = size != n.size;
    f.data.assign(size_t(size), 0);
    for (auto& [rec, vals] : extents[ino]) {
      try {
        Bytes d;
        bool more = true;
        for (size_t i = 0; i < vals.size() && more; i++) {
          Extent e = Extent::decode(vals[i]);
          d += e.data;
          for (auto& b : e.bps) d += p.read_block(b);
          more = e.more;
        }
        f.damaged |= more || d.size() > rs;
        if (rec > size / rs) continue;
        u64 at = rec * rs;
        if (at >= size) continue;
        memcpy(f.data.data() + at, d.data(), size_t(std::min<u64>(d.size(), size - at)));
      } catch (const std::exception&) {
        f.damaged = true;
      }
    }
    rep.files++;
    rep.damaged += f.damaged;
    emit(f);
  };
  walk(1, "");
  // Directories whose parents were lost keep their contents under /lost+found.
  for (auto& [ino, n] : inodes)
    if (ino != 1 && !named.count(ino) && n.nlink) walk(ino, "/lost+found/" + std::to_string(ino));
}
}  // namespace

SalvageReport salvage(const std::vector<DiskP>& disks, const OpenOptions& o, bool raw,
                      const std::function<void(const SalvagedFile&)>& emit) {
  SalvageReport rep;
  OpenOptions ro = o;
  ro.readonly = true;
  auto ubers = Pool::scan_ubers(disks);
  for (size_t i = 0; i < ubers.size() && !raw; i++) {
    if (i && ubers[i].txg == ubers[i - 1].txg) continue;
    try {
      ro.max_txg = ubers[i].txg;
      auto p = std::make_unique<Pool>(disks, ro);
      Bp mos = p->mos_root();
      Tree t(p.get(), Tree::kMos, mos);
      Bp root;
      t.scan("D", [&](const Bytes& k, const Bytes& v) {
        if (k[0] == 'D' && Dataset::decode(p.get(), 0, v)->name == "main")
          root = Dataset::decode(p.get(), 0, v)->tree.root();
        return root.null();
      });
      if (root.null()) continue;
      Records recs;
      bool complete = true;
      gather(*p, root, recs, 0, complete);
      if (!recs.count(fs_key(1, kRecInode))) continue;
      rep.method = "uberblock " + std::to_string(ubers[i].txg);
      rep.incomplete = !complete;
      restore(*p, recs, rep, emit);
      return rep;
    } catch (const Error& e) {
      if (e.code == EACCES) throw;
    }
  }
  // No usable root: rebuild the namespace from whatever leaves are still on the devices.
  rep.method = "leaf scan";
  rep.incomplete = true;
  Records recs;
  rep.leaves = scan_leaves(disks, recs);
  Pool bare(Layout{}, 1);
  bare.opt.readonly = true;
  if (!ubers.empty()) {
    Reader r(ubers[0].body);
    r.raw(12 + 24 + 2);
    bare.layout.record = r.fix32();
  }
  bare.devs = match_slots(disks, recs);
  restore(bare, recs, rep, emit);
  return rep;
}

}  // namespace strata
