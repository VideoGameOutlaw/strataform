// A compact model of the copy-on-write B+tree: the same insert, split, merge and reference-count
// rules as src/btree.cpp and src/pool_alloc.cpp with a small fan-out. Tests replay recorded runs
// of the C++ code and require identical tree shapes, write counts and reference counts.

export interface Kid {
  key: string;
  block: number; // where the child is stored, or -1 while it only exists in memory
  node: Node | null;
}
export interface Node {
  leaf: boolean;
  keys: string[]; // leaf only
  kids: Kid[]; // internal only
}
export interface Stored {
  node: Node; // immutable once written
  birth: number;
  cells: number[]; // the copies on the device
  sum: number;
}
export interface Shape {
  keys?: string[];
  kids?: [string, Shape][];
}

const cloneNode = (n: Node): Node => ({ leaf: n.leaf, keys: [...n.keys], kids: n.kids.map((k) => ({ ...k })) });
const size = (n: Node): number => (n.leaf ? n.keys.length : n.kids.length);

export class CowTree {
  store = new Map<number, Stored>();
  refs = new Map<number, number>(); // only counts above one, as on disk
  snapshots: { name: string; root: number }[] = [];
  root = -1;
  txg = 1;
  lastWritten: number[] = [];
  private dirty: Node | null = null;
  private nextId = 1;
  private used: boolean[];
  private pendingFree: number[] = [];
  private cursor = 0;

  readonly fanout: number;
  readonly cells: number;
  readonly copies: number;
  constructor(fanout = 4, cells = 4096, copies = 1) {
    this.fanout = fanout;
    this.cells = cells;
    this.copies = copies;
    this.used = new Array<boolean>(cells).fill(false);
  }

  get isDirty(): boolean {
    return this.dirty !== null;
  }
  cellUsed(i: number): boolean {
    return this.used[i]!;
  }
  cellPending(i: number): boolean {
    return this.pendingFree.includes(i);
  }
  freeCells(): number {
    return this.used.reduce((n, u) => n + (u ? 0 : 1), 0);
  }
  top(): Node | null {
    return this.dirty ?? (this.root < 0 ? null : this.store.get(this.root)!.node);
  }
  child(k: Kid): Node {
    return k.node ?? this.store.get(k.block)!.node;
  }
  refCount(b: number): number {
    return this.refs.get(b) ?? 1;
  }

  has(key: string): boolean {
    let n = this.top();
    while (n && !n.leaf) n = this.child(n.kids[this.find(n, key)]!);
    return n !== null && n.keys.includes(key);
  }
  keys(root = -1): string[] {
    const out: string[] = [];
    const walk = (n: Node): void => {
      if (n.leaf) out.push(...n.keys);
      else n.kids.forEach((k) => walk(this.child(k)));
    };
    const start = root < 0 ? this.top() : this.store.get(root)!.node;
    if (start) walk(start);
    return out;
  }

  private find(n: Node, key: string): number {
    let i = 0;
    while (i + 1 < n.kids.length && n.kids[i + 1]!.key <= key) i++;
    return i;
  }

  ref(b: number): void {
    this.refs.set(b, this.refCount(b) + 1);
  }
  unref(b: number): void {
    const n = this.refCount(b);
    if (n === 1) {
      this.pendingFree.push(...this.store.get(b)!.cells);
      this.store.delete(b);
    } else if (n === 2) this.refs.delete(b);
    else this.refs.set(b, n - 1);
  }

  /** Takes a private copy of a stored node and gives up this tree's claim on the original. */
  private own(b: number): Node {
    const copy = cloneNode(this.store.get(b)!.node);
    if (this.refCount(b) > 1) for (const k of copy.kids) this.ref(k.block);
    this.unref(b);
    return copy;
  }
  private ownKid(k: Kid): Node {
    if (!k.node) {
      k.node = this.own(k.block);
      k.block = -1;
    }
    return k.node;
  }
  private ownRoot(): Node {
    if (!this.dirty) {
      this.dirty = this.root < 0 ? { leaf: true, keys: [], kids: [] } : this.own(this.root);
      this.root = -1;
    }
    return this.dirty;
  }

  private insert(n: Node, key: string): Kid | null {
    if (n.leaf) {
      const i = n.keys.findIndex((k) => k >= key);
      if (i >= 0 && n.keys[i] === key) return null;
      n.keys.splice(i < 0 ? n.keys.length : i, 0, key);
    } else {
      const i = this.find(n, key);
      const kid = n.kids[i]!;
      if (key < kid.key) kid.key = key;
      const s = this.insert(this.ownKid(kid), key);
      if (s) n.kids.splice(i + 1, 0, s);
    }
    if (size(n) <= this.fanout) return null;
    const cut = size(n) >> 1;
    const right: Node = { leaf: n.leaf, keys: n.keys.splice(cut), kids: n.kids.splice(cut) };
    return { key: right.leaf ? right.keys[0]! : right.kids[0]!.key, block: -1, node: right };
  }

  put(key: string): void {
    const r = this.ownRoot();
    const s = this.insert(r, key);
    if (s) {
      const first = r.leaf ? r.keys[0]! : r.kids[0]!.key;
      this.dirty = { leaf: false, keys: [], kids: [{ key: first, block: -1, node: r }, s] };
    }
  }

  private rebalance(n: Node, i: number): void {
    const c = n.kids[i]!.node!;
    if (n.kids.length === 1 && size(c) === 0) n.kids = [];
    if (size(c) >= this.fanout >> 1 || n.kids.length < 2) return;
    const l = i ? i - 1 : i;
    if (size(this.child(n.kids[l]!)) + size(this.child(n.kids[l + 1]!)) > this.fanout) {
      if (size(c) === 0) n.kids.splice(i, 1);
      return;
    }
    const a = this.ownKid(n.kids[l]!);
    const b = this.ownKid(n.kids[l + 1]!);
    if (!b.leaf && b.kids.length) b.kids[0]!.key = n.kids[l + 1]!.key;
    a.keys.push(...b.keys);
    a.kids.push(...b.kids);
    n.kids.splice(l + 1, 1);
  }
  private erase(n: Node, key: string): void {
    if (n.leaf) {
      n.keys.splice(n.keys.indexOf(key), 1);
      return;
    }
    const i = this.find(n, key);
    this.erase(this.ownKid(n.kids[i]!), key);
    this.rebalance(n, i);
  }
  del(key: string): boolean {
    if (!this.has(key)) return false;
    this.erase(this.ownRoot(), key);
    while (!this.dirty!.leaf && this.dirty!.kids.length === 1) this.dirty = this.ownKid(this.dirty!.kids[0]!);
    if (size(this.dirty!) === 0) this.dirty = null;
    return true;
  }

  private allocate(): number {
    for (let n = 0; n < this.cells; n++) {
      const i = (this.cursor + n) % this.cells;
      if (this.used[i]) continue;
      this.used[i] = true;
      this.cursor = i + 1;
      return i;
    }
    throw new Error("device full");
  }
  private write(n: Node): number {
    for (const k of n.kids)
      if (k.node) {
        k.block = this.write(k.node);
        k.node = null;
      }
    const id = this.nextId++;
    const cells = Array.from({ length: this.copies }, () => this.allocate());
    this.store.set(id, { node: n, birth: this.txg, cells, sum: this.checksum(n) });
    this.lastWritten.push(id);
    return id;
  }
  /** Covers the children's checksums, so any change below changes every sum above it. */
  checksum(n: Node): number {
    let h = n.leaf ? 17 : 31;
    const mix = (v: number): void => {
      h = Math.imul(h ^ v, 0x01000193) >>> 0;
    };
    for (const k of n.keys) for (const c of k) mix(c.charCodeAt(0));
    for (const k of n.kids) {
      for (const c of k.key) mix(c.charCodeAt(0));
      mix(this.store.get(k.block)?.sum ?? 0);
    }
    return h;
  }

  /** Writes every dirty node, children before parents, and returns how many that was. */
  flush(): number {
    this.lastWritten = [];
    if (this.dirty) {
      this.root = this.write(this.dirty);
      this.dirty = null;
    }
    return this.lastWritten.length;
  }
  /** Publishes the new root: only now may cells freed by this group be reused. */
  commit(): void {
    for (const c of this.pendingFree) this.used[c] = false;
    this.pendingFree = [];
    this.txg++;
  }
  snapshot(name: string): void {
    if (this.root < 0) return;
    this.ref(this.root);
    this.snapshots.push({ name, root: this.root });
  }
  private drop(b: number): void {
    if (this.refCount(b) === 1) for (const k of this.store.get(b)!.node.kids) this.drop(k.block);
    this.unref(b);
  }
  dropSnapshot(i: number): void {
    const s = this.snapshots.splice(i, 1)[0];
    if (s) this.drop(s.root);
  }
  shape(n: Node | null = this.top()): Shape | null {
    if (!n) return null;
    return n.leaf ? { keys: n.keys } : { kids: n.kids.map((k) => [k.key, this.shape(this.child(k))!]) };
  }
  refHistogram(): [number, number][] {
    const h = new Map<number, number>();
    for (const r of this.refs.values()) h.set(r, (h.get(r) ?? 0) + 1);
    return [...h].sort((a, b) => a[0] - b[0]);
  }
}
