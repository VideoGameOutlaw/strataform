// Fragmentation and defragmentation of files whose extents may be shared with a snapshot.
export interface Piece {
  id: number; // extent identity: shared by every file that points at it
}
export class ExtentMap {
  at = new Map<number, number>(); // extent -> cell
  refs = new Map<number, number>();
  files: { name: string; pieces: Piece[] }[] = [];
  snapshot: { name: string; pieces: Piece[] }[] | null = null;
  moves: { id: number; from: number; to: number }[] = [];
  private nextId = 1;
  readonly cells: number;
  constructor(cells: number) {
    this.cells = cells;
  }
  private occupied(): Set<number> {
    return new Set(this.at.values());
  }
  private alloc(from: number): number {
    const used = this.occupied();
    for (let n = 0; n < this.cells; n++) {
      const c = (from + n) % this.cells;
      if (!used.has(c)) return c;
    }
    return -1;
  }
  create(name: string, length: number): boolean {
    const pieces: Piece[] = [];
    let cursor = 0;
    if (this.cells - this.at.size < length) return false;
    for (let i = 0; i < length; i++) {
      const c = this.alloc(cursor);
      const id = this.nextId++;
      this.at.set(id, c);
      this.refs.set(id, 1);
      pieces.push({ id });
      cursor = c + 1;
    }
    this.files.push({ name, pieces });
    return true;
  }
  takeSnapshot(): void {
    this.dropSnapshot();
    this.snapshot = this.files.map((f) => ({ name: f.name, pieces: [...f.pieces] }));
    for (const f of this.files) for (const p of f.pieces) this.refs.set(p.id, this.refs.get(p.id)! + 1);
  }
  dropSnapshot(): void {
    for (const f of this.snapshot ?? []) for (const p of f.pieces) this.unref(p.id);
    this.snapshot = null;
  }
  private unref(id: number): void {
    const n = this.refs.get(id)! - 1;
    if (n === 0) {
      this.refs.delete(id);
      this.at.delete(id);
    } else this.refs.set(id, n);
  }
  /** Copy-on-write overwrite of one piece: the new extent goes wherever the cursor finds room. */
  overwrite(file: number, index: number, hint: number): boolean {
    const c = this.alloc(hint);
    if (c < 0) return false;
    const f = this.files[file]!;
    const id = this.nextId++;
    this.at.set(id, c);
    this.refs.set(id, 1);
    this.unref(f.pieces[index]!.id);
    f.pieces[index] = { id };
    return true;
  }
  fragments(list = this.files): number {
    let n = 0;
    for (const f of list)
      for (let i = 1; i < f.pieces.length; i++)
        if (this.at.get(f.pieces[i]!.id) !== this.at.get(f.pieces[i - 1]!.id)! + 1) n++;
    return n;
  }
  /** Moves each fragmented file's extents, in order, to the first free run that holds it. Every
   *  reference follows the move, so what was shared stays shared. */
  defrag(): number {
    const from = new Map<number, number>();
    for (let pass = 0; pass < 4; pass++) if (!this.pass(from)) break;
    this.moves = [...from].map(([id, old]) => ({ id, from: old, to: this.at.get(id)! })).filter((m) => m.from !== m.to);
    return this.moves.length;
  }
  /** One round over the files; a file that moved may open a run long enough for another. */
  private pass(from: Map<number, number>): boolean {
    let moved = false;
    for (const f of this.files) {
      if (this.fragments([f]) === 0) continue;
      const used = this.occupied();
      let start = -1;
      for (let c = 0, run = 0; c < this.cells; c++) {
        run = used.has(c) ? 0 : run + 1;
        if (run === f.pieces.length) {
          start = c - run + 1;
          break;
        }
      }
      if (start < 0) continue;
      f.pieces.forEach((p, i) => {
        if (!from.has(p.id)) from.set(p.id, this.at.get(p.id)!);
        this.at.set(p.id, start + i);
      });
      moved = true;
    }
    return moved;
  }
}
