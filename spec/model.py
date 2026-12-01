#!/usr/bin/env python3
"""Executable specification of the visible file system, run in lockstep with the C++ one.

    python3 spec/model.py PATH_TO_STRATAFORM [--ops 200000] [--seed 1] [--record 4096]

Random commands go to `strataform oracle` and to the model below; every result line must match.
A disagreement is minimised by delta debugging and printed. Standard library only.
"""
import argparse
import random
import subprocess
import sys
import zlib

DIR, REG, LNK = 0o040000, 0o100000, 0o120000


class Err(Exception):
    pass


def pattern(seed, length):
    unit = bytes(((seed * (i + 1) * 167 + i * i) >> 3) & 255 for i in range(61))
    return (unit * (length // 61 + 1))[:length]


class Node:
    __slots__ = ("kind", "perm", "nlink", "parent", "data", "entries", "xattrs")

    def __init__(self, kind, perm, parent=0, data=b""):
        self.kind, self.perm, self.parent = kind, perm, parent
        self.nlink = 2 if kind == DIR else 1
        self.data = bytearray(data)
        self.entries = {}  # name -> inode; insertion order is readdir order
        self.xattrs = {}

    def clone(self):
        n = Node(self.kind, self.perm, self.parent, self.data)
        n.nlink, n.entries, n.xattrs = self.nlink, dict(self.entries), dict(self.xattrs)
        return n


class Model:
    def __init__(self, record):
        self.record = record
        self.nodes = {1: Node(DIR, 0o755, 1)}
        self.next = 2
        self.quota = (0, 0)
        self.slots, self.snaps = {}, {}
        self.tx = None

    # ---- names
    def find(self, path, follow, want_parent):
        todo = [c for c in reversed(path.split("/")) if c]
        at, here, hops = 1, (1, 1, ""), 0
        if not todo and want_parent:
            raise Err("EINVAL")
        while todo:
            name = todo.pop()
            d = self.nodes[at]
            if d.kind != DIR:
                raise Err("ENOTDIR")
            if name not in d.entries:
                if not todo and (follow or want_parent):
                    return (at, 0, name)
                raise Err("ENOENT")
            ino = d.entries[name]
            n = self.nodes[ino]
            if n.kind == LNK and (todo or (follow and not want_parent)):
                hops += 1
                if hops > 40:
                    raise Err("ELOOP")
                target = n.data.decode()
                if target.startswith("/"):
                    at = 1
                here = (at, at, "")
                todo += [c for c in reversed(target.split("/")) if c]
                continue
            here = (at, ino, name)
            at = ino
        return here

    def existing(self, path, follow=True):
        ino = self.find(path, follow, False)[1]
        if not ino:
            raise Err("ENOENT")
        return ino

    def file(self, path):
        ino = self.existing(path)
        if self.nodes[ino].kind == DIR:
            raise Err("EISDIR")
        return ino

    # ---- helpers
    def charge(self, size, inodes):
        qb, qi = self.quota
        used = sum(len(n.data) for n in self.nodes.values() if n.kind == REG)
        if (size > 0 and qb and used + size > qb) or (inodes and qi and len(self.nodes) + inodes > qi):
            raise Err("EDQUOT")

    def make(self, path, kind, perm, data=b""):
        d, ino, name = self.find(path, False, True)
        if ino:
            raise Err("EEXIST")
        self.charge(0, 1)
        self.nodes[self.next] = Node(kind, perm, d, data)
        self.nodes[d].entries[name] = self.next
        if kind == DIR:
            self.nodes[d].nlink += 1
        self.next += 1
        return "0"

    def release(self, ino):
        n = self.nodes.get(ino)
        if n and n.nlink == 0 and ino not in self.slots.values():
            del self.nodes[ino]

    def put(self, ino, off, data):
        n = self.nodes[ino]
        if data:
            end = off + len(data)
            if end > len(n.data):
                self.charge(end - len(n.data), 0)
                n.data.extend(bytes(end - len(n.data)))
            n.data[off:end] = data
        return str(len(data))

    def get(self, ino, off, length):
        if self.nodes[ino].kind == DIR:
            raise Err("EISDIR")
        b = bytes(self.nodes[ino].data[off:off + length])
        return "%d:%d" % (len(b), zlib.adler32(b))

    def resize(self, ino, length):
        n = self.nodes[ino]
        if length > len(n.data):
            self.charge(length - len(n.data), 0)
            n.data.extend(bytes(length - len(n.data)))
        else:
            del n.data[length:]

    def stat(self, ino):
        n = self.nodes[ino]
        return "%o %d %d" % (n.kind | n.perm, n.nlink, len(n.entries) if n.kind == DIR else len(n.data))

    # ---- commands
    def c_mkdir(self, p): return self.make(p, DIR, 0o755)
    def c_create(self, p): return self.make(p, REG, 0o644)
    def c_symlink(self, t, p): return self.make(p, LNK, 0o777, t.encode())

    def drop(self, path, want_dir):
        d, ino, name = self.find(path, False, True)
        if not ino:
            raise Err("ENOENT")
        n = self.nodes[ino]
        if want_dir and n.kind != DIR:
            raise Err("ENOTDIR")
        if not want_dir and n.kind == DIR:
            raise Err("EISDIR")
        if n.entries:
            raise Err("ENOTEMPTY")
        del self.nodes[d].entries[name]
        if n.kind == DIR:
            self.nodes[d].nlink -= 1
        n.nlink = 0 if n.kind == DIR else n.nlink - 1
        self.release(ino)
        return "0"

    def c_unlink(self, p): return self.drop(p, False)
    def c_rmdir(self, p): return self.drop(p, True)

    def c_link(self, a, b):
        ino = self.existing(a, False)
        d, target, name = self.find(b, False, True)
        if target:
            raise Err("EEXIST")
        if self.nodes[ino].kind == DIR:
            raise Err("EPERM")
        self.nodes[ino].nlink += 1
        self.nodes[d].entries[name] = ino
        return "0"

    def below(self, d, ancestor):
        while True:
            if d == ancestor:
                return True
            if d == 1:
                return False
            d = self.nodes[d].parent

    def c_rename(self, a, b, flags):
        ad, ai, an = self.find(a, False, True)
        bd, bi, bn = self.find(b, False, True)
        if not ai:
            raise Err("ENOENT")
        if flags == "1" and bi:
            raise Err("EEXIST")
        if flags == "2" and not bi:
            raise Err("ENOENT")
        adir = self.nodes[ai].kind == DIR
        bdir = bool(bi) and self.nodes[bi].kind == DIR
        if adir and self.below(bd, ai):
            raise Err("EINVAL")
        if flags == "2" and bdir and self.below(ad, bi):
            raise Err("EINVAL")
        if ai == bi:
            return "0"
        if bi and flags != "2":
            if adir and not bdir:
                raise Err("ENOTDIR")
            if bdir and not adir:
                raise Err("EISDIR")
            if bdir and self.nodes[bi].entries:
                raise Err("ENOTEMPTY")
        del self.nodes[ad].entries[an]
        if bi:
            del self.nodes[bd].entries[bn]
        self.nodes[bd].entries[bn] = ai
        if adir:
            self.nodes[ad].nlink -= 1
            self.nodes[bd].nlink += 1
            self.nodes[ai].parent = bd
        if bdir:
            self.nodes[bd].nlink -= 1
        if flags == "2":
            self.nodes[ad].entries[an] = bi
            if bdir:
                self.nodes[ad].nlink += 1
                self.nodes[bi].parent = ad
        elif bi:
            n = self.nodes[bi]
            n.nlink = 0 if bdir else n.nlink - 1
            self.release(bi)
        return "0"

    def c_write(self, p, off, n, seed): return self.put(self.file(p), int(off), pattern(int(seed), int(n)))
    def c_read(self, p, off, n): return self.get(self.existing(p), int(off), int(n))

    def c_trunc(self, p, n):
        self.resize(self.file(p), int(n))
        return "0"

    def c_punch(self, p, off, n):
        d = self.nodes[self.file(p)].data
        lo, hi = int(off), min(len(d), int(off) + int(n))
        if lo < hi:
            d[lo:hi] = bytes(hi - lo)
        return "0"

    def c_reflink(self, a, b):
        src = self.existing(a)
        if self.nodes[src].kind == DIR:
            raise Err("EISDIR")
        dst = self.file(b)
        n = len(self.nodes[src].data)
        if n == 0:
            return "0"
        if n % self.record and n < len(self.nodes[dst].data):
            raise Err("EINVAL")
        if src == dst:
            raise Err("EINVAL")
        if n > len(self.nodes[dst].data):
            self.resize(dst, n)
        self.nodes[dst].data[:n] = self.nodes[src].data
        return str(n)

    def c_stat(self, p): return self.stat(self.existing(p))
    def c_lstat(self, p): return self.stat(self.existing(p, False))

    def c_readlink(self, p):
        n = self.nodes[self.existing(p, False)]
        if n.kind != LNK:
            raise Err("EINVAL")
        return n.data.decode()

    def c_ls(self, p):
        n = self.nodes[self.existing(p)]
        if n.kind != DIR:
            raise Err("ENOTDIR")
        return "[" + "".join(e + " " for e in n.entries) + "]"

    def c_setx(self, p, k, v):
        self.nodes[self.existing(p)].xattrs[k] = v
        return "0"

    def c_getx(self, p, k):
        x = self.nodes[self.existing(p)].xattrs
        if k not in x:
            raise Err("ENODATA")
        return x[k]

    def c_delx(self, p, k):
        if self.nodes[self.existing(p)].xattrs.pop(k, None) is None:
            raise Err("ENODATA")
        return "0"

    def c_listx(self, p):
        return "[" + "".join(k + " " for k in sorted(self.nodes[self.existing(p)].xattrs)) + "]"

    def c_chmod(self, p, m):
        self.nodes[self.existing(p)].perm = int(m, 8)
        return "0"

    def c_open(self, p, s):
        ino = self.file(p)
        if s in self.slots:
            raise Err("EBUSY")
        self.slots[s] = ino
        return "0"

    def slot(self, s):
        if s not in self.slots:
            raise Err("EBADF")
        return self.slots[s]

    def c_close(self, s):
        ino = self.slot(s)
        del self.slots[s]
        self.release(ino)
        return "0"

    def c_hwrite(self, s, off, n, seed): return self.put(self.slot(s), int(off), pattern(int(seed), int(n)))
    def c_hread(self, s, off, n): return self.get(self.slot(s), int(off), int(n))

    def c_quota(self, b, i):
        self.quota = (int(b), int(i))
        return "0"

    def durable(self):
        if self.tx == "running":
            raise Err("EINVAL")

    def c_fsync(self):
        self.durable()
        return "0"

    c_sync = c_fsync

    def c_snap(self, n):
        self.durable()
        if n in self.snaps:
            raise Err("EEXIST")
        self.snaps[n] = self.dump()
        return "0"

    def c_dropsnap(self, n):
        self.durable()
        if self.snaps.pop(n, None) is None:
            raise Err("ENOENT")
        return "0"

    def c_sdump(self, n):
        if n not in self.snaps:
            raise Err("ENOENT")
        return str(zlib.adler32(self.snaps[n].encode()))

    def c_dump(self): return str(zlib.adler32(self.dump().encode()))

    def dump(self):
        paths = {}

        def walk(d, at):
            for name, ino in self.nodes[d].entries.items():
                paths[at + "/" + name] = ino
                if self.nodes[ino].kind == DIR:
                    walk(ino, at + "/" + name)

        walk(1, "")
        first, out = {}, []
        for p in sorted(paths):
            ino = paths[p]
            n = self.nodes[ino]
            line = p + " " + self.stat(ino) + " "
            if ino in first:
                out.append(line + "= " + first[ino] + "\n")
                continue
            first[ino] = p
            if n.kind == LNK:
                line += "-> " + n.data.decode()
            if n.kind == REG:
                line += "%08x" % zlib.adler32(bytes(n.data))
            for k in sorted(n.xattrs):
                line += " %s=%s" % (k, n.xattrs[k])
            out.append(line + "\n")
        return "".join(out)

    def one(self, line):
        w = line.split()
        try:
            return getattr(self, "c_" + w[0])(*w[1:])
        except Err as e:
            return str(e)

    def exec(self, line):
        verb = line.split()[0]
        if verb == "crash":
            return "0"
        if verb == "fsck":
            return "0"
        if verb == "txbegin":
            self.tx = []
            return ""
        if isinstance(self.tx, list) and verb not in ("txcommit", "txabort"):
            self.tx.append(line)
            return ""
        if isinstance(self.tx, list):
            lines, self.tx = self.tx, "running"
            saved = ({i: n.clone() for i, n in self.nodes.items()}, self.next, self.quota,
                     dict(self.slots), dict(self.snaps))
            out = "".join(self.one(x) + ";" for x in lines)
            self.tx = None
            if verb == "txcommit":
                return out + "0"
            self.nodes, self.next, self.quota, self.slots, self.snaps = saved
            return out + "ECANCELED"
        if verb in ("txcommit", "txabort"):
            return "EINVAL"
        return self.one(line)


def command(rng, state):
    leaf = lambda: rng.choice("abcde")
    folder = lambda: rng.choice(["", "", "/d", "/d", "/d/e", "/f", "/s"])

    def path():
        k = rng.randrange(12)
        return ["/d", "/d/e", "/f"][k] if k < 3 else folder() + "/" + leaf()

    n = lambda m: str(rng.randrange(m))
    if state["tx"]:
        if rng.randrange(4) == 0:
            state["tx"] = False
            return rng.choice(["txcommit", "txcommit", "txabort"])
        kinds = TX_KINDS
    else:
        kinds = ALL_KINDS
    k = rng.choice(kinds)
    if k in ("create", "mkdir", "unlink", "rmdir", "stat", "lstat", "readlink", "listx"):
        return k + " " + path()
    if k == "write":
        return "write %s %s %s %s" % (path(), n(rng.choice([3000, 3000, 30000])), n(rng.choice([2500, 2500, 12000])), n(1000))
    if k == "trunc":
        return "trunc %s %s" % (path(), n(30000))
    if k == "punch":
        return "punch %s %s %d" % (path(), n(20000), 1 + rng.randrange(20000))
    if k == "rename":
        return "rename %s %s %s" % (path(), path(), rng.choice("0001210"))
    if k in ("link", "reflink"):
        return "%s %s %s" % (k, path(), path())
    if k == "symlink":
        return "symlink %s %s" % (rng.choice([folder() + "/" + leaf(), leaf()]), rng.choice([path(), "/s"]))
    if k == "setx":
        return "setx %s x%s v%s" % (path(), n(3), n(1000))
    if k in ("getx", "delx"):
        return "%s %s x%s" % (k, path(), n(3))
    if k == "chmod":
        return "chmod %s %s" % (path(), rng.choice(["600", "755"]))
    if k == "read":
        return "read %s %s %s" % (path(), n(30000), n(30000))
    if k == "ls":
        return "ls %s/" % folder()
    if k == "open":
        return "open %s %s" % (path(), n(3))
    if k == "close":
        return "close " + n(3)
    if k == "hwrite":
        return "hwrite %s %s %s %s" % (n(3), n(5000), n(3000), n(1000))
    if k == "hread":
        return "hread %s %s %s" % (n(3), n(5000), n(5000))
    if k == "quota":
        return rng.choice(["quota 0 0", "quota %d %d" % (20000 + rng.randrange(90000), 8 + rng.randrange(20))])
    if k in ("snap", "dropsnap", "sdump"):
        return "%s n%s" % (k, n(3))
    if k == "txbegin":
        state["tx"] = True
    return k


TX_KINDS = (["create"] * 10 + ["mkdir"] * 5 + ["write"] * 16 + ["trunc"] * 3 + ["punch"] * 3 + ["rename"] * 12 +
            ["link"] * 4 + ["symlink"] * 3 + ["unlink"] * 6 + ["rmdir"] * 3 + ["setx"] * 4 + ["delx"] * 2 +
            ["chmod"] * 2 + ["reflink"] * 3 + ["read"] * 4)
ALL_KINDS = (TX_KINDS + ["txbegin"] * 2 + ["fsync"] * 5 + ["sync"] + ["snap", "dropsnap", "sdump", "crash", "fsck"] +
             ["stat", "lstat", "ls", "readlink", "getx", "listx", "open", "open", "close", "close", "hwrite",
              "hwrite", "hread", "hread", "quota", "dump"])


class Oracle:
    def __init__(self, binary, record):
        self.p = subprocess.Popen([binary, "oracle", "--record", str(record)], stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, text=True, bufsize=1 << 16)

    def run(self, lines):
        self.p.stdin.write("\n".join(lines) + "\nflush\n")
        self.p.stdin.flush()
        return [self.p.stdout.readline().rstrip("\n") for _ in lines]


def compare(oracle, lines, record):
    """Index of the first disagreement on a fresh volume, with both answers; or None."""
    model = Model(record)
    for start in range(0, len(lines), 500):
        part = lines[start:start + 500]
        got = oracle.run((["reset"] if start == 0 else []) + part)
        if start == 0:
            got = got[1:]
        for i, line in enumerate(part):
            want = model.exec(line)
            # Open slots do not survive a crash: the generator only crashes without any.
            if got[i] != want:
                return start + i, got[i], want
    return None


def generate(rng, length):
    state, lines, opened = {"tx": False}, [], set()
    while len(lines) < length or state["tx"]:
        c = command(rng, state)
        w = c.split()
        if w[0] == "open":
            opened.add(w[2])
        if w[0] == "close":
            opened.discard(w[1])
        if w[0] == "crash":
            lines += ["close " + s for s in sorted(opened)]
            opened.clear()
        lines.append(c)
    return lines + ["close 0", "close 1", "close 2", "dump", "fsck"]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("binary")
    ap.add_argument("--ops", type=int, default=200000)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--record", type=int, default=4096)
    a = ap.parse_args()
    oracle, total, seed = Oracle(a.binary, a.record), 0, a.seed
    while total < a.ops:
        lines = generate(random.Random(seed), 1500)
        bad = compare(oracle, lines, a.record)
        if bad:
            lines = lines[:bad[0] + 1]
            chunk = len(lines) // 2
            while chunk:
                i = 0
                while i + chunk <= len(lines):
                    t = lines[:i] + lines[i + chunk:]
                    if t and compare(oracle, t, a.record):
                        lines = t
                    else:
                        i += chunk
                chunk //= 2
            print("seed %d disagrees; minimised to:" % seed)
            print("\n".join("  " + x for x in lines))
            print("volume %r, specification %r" % compare(oracle, lines, a.record)[1:])
            return 1
        total += len(lines)
        seed += 1
    print("%d commands in %d sequences: no differences" % (total, seed - a.seed))
    return 0


if __name__ == "__main__":
    sys.exit(main())
