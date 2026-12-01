// Section 4: fragmentation and sharing-aware defragmentation.
import { ExtentMap } from "./extents.ts";
import { animate, buttons, byId, core, iron, label, onResize, surface } from "./pen.ts";

const kCells = 192;

export function startFace(): void {
  const canvas = byId<HTMLCanvasElement>("face");
  const note = byId("face-note");
  let m = new ExtentMap(kCells);
  let moved = new Map<number, number>(); // extent -> previous cell
  let seed = 11;
  let stop = (): void => {};
  const rnd = (n: number): number => {
    seed = (Math.imul(seed, 1664525) + 1013904223) >>> 0;
    return (seed >>> 9) % n;
  };
  const say = (s: string): void => {
    note.textContent = s;
  };
  const count = (n: number, what: string): string => `${n} ${what}${n === 1 ? "" : "s"}`;

  function draw(p = 1): void {
    const w = Math.max(200, canvas.clientWidth);
    const cols = w < 480 ? 12 : w < 800 ? 18 : 24;
    const rows = Math.ceil(kCells / cols);
    const pad = 8;
    const cw = (w - 2 * pad) / cols;
    const ch = Math.max(24, Math.min(36, cw * 0.8));
    const s = surface(canvas, rows * ch + 2 * pad);
    const g = s.g;
    const pos = (i: number): [number, number] => [pad + (i % cols) * cw, pad + Math.floor(i / cols) * ch];
    g.strokeStyle = "rgba(42,36,29,.16)";
    g.lineWidth = 1;
    for (let i = 0; i < kCells; i++) {
      const [x, y] = pos(i);
      g.strokeRect(x + 0.5, y + 0.5, cw - 1, ch - 3);
    }
    const held = new Set((m.snapshot ?? []).flatMap((f) => f.pieces.map((q) => q.id)));
    const seen = new Set<number>();
    const piece = (id: number, file: number, idx: number, ghost: boolean): void => {
      if (seen.has(id)) return;
      seen.add(id);
      const [x1, y1] = pos(m.at.get(id)!);
      const from = moved.get(id);
      const [x0, y0] = from === undefined ? [x1, y1] : pos(from);
      const e = p * p * (3 - 2 * p);
      const x = x0 + (x1 - x0) * e;
      const y = y0 + (y1 - y0) * e;
      core(g, x, y, cw, ch - 2, [0, 3, 2][file] ?? 5);
      if (ghost) {
        g.fillStyle = "rgba(245,239,223,.6)";
        g.fillRect(x + 1, y + 1, cw - 2, ch - 4);
      }
      if (cw > 19) {
        g.fillStyle = "rgba(255,250,238,.8)";
        g.fillRect(x + cw / 2 - 9, y + ch / 2 - 8, 18, 14);
        label(g, String(idx), x + cw / 2, y + ch / 2 - 0.5, 10);
      }
      if (held.has(id)) {
        g.fillStyle = iron;
        g.beginPath();
        g.arc(x + cw - 5, y + 5, 2.6, 0, 7);
        g.fill();
      }
    };
    m.files.forEach((f, fi) => f.pieces.forEach((q, i) => piece(q.id, fi, i, false)));
    (m.snapshot ?? []).forEach((f, fi) => f.pieces.forEach((q, i) => piece(q.id, fi, i, true)));
  }
  function show(ms = 0): void {
    stop();
    if (!ms) moved = new Map();
    stop = ms ? animate(ms, draw) : (draw(1), () => {});
  }
  const status = (): string =>
    `${count(m.fragments(), "break")} in order, ${kCells - m.at.size} cells free.`;
  function again(): void {
    m = new ExtentMap(kCells);
    m.create("a", 24);
    m.create("b", 16);
    m.create("c", 20);
    say("Three files, laid down in order. " + status());
    show();
  }
  buttons("quarry", {
    scatter: () => {
      let n = 0;
      for (let i = 0; i < 10; i++) {
        const f = rnd(m.files.length);
        if (m.overwrite(f, rnd(m.files[f]!.pieces.length), rnd(kCells))) n++;
      }
      say(`${count(n, "extent")} overwritten, each into a new place. ${m.snapshot ? "The snapshot keeps the replaced ones. " : ""}${status()}`);
      show();
    },
    keep: () => {
      m.takeSnapshot();
      say("Snapshot taken: every extent is now shared, marked with a dot. No space was used.");
      show();
    },
    forget: () => {
      if (!m.snapshot) return say("There is no snapshot.");
      const before = m.at.size;
      m.dropSnapshot();
      say(`Snapshot dropped, ${count(before - m.at.size, "extent")} freed. ${status()}`);
      show();
    },
    dress: () => {
      const held = m.at.size;
      const n = m.defrag();
      moved = new Map(m.moves.map((v) => [v.id, v.from]));
      if (!n) {
        say("Nothing to move: either every file is in order or no free run is long enough. " + status());
        show();
        return;
      }
      say(`${count(n, "extent")} moved, ${held === m.at.size ? "none duplicated" : "some duplicated"}. ${status()}`);
      show(1500);
    },
    again,
  });
  again();
  onResize(canvas, () => draw(1));
}
