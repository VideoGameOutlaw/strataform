// Section 1: the copy-on-write tree and the core tray it is stored in.
import { CowTree, type Node } from "./cow.ts";
import { animate, buttons, byId, copper, core, crack, grid, ink, iron, label, onResize, rock, rocks, surface } from "./pen.ts";

const kCells = 144;

export function startCore(): void {
  const treeCanvas = byId<HTMLCanvasElement>("tree");
  const trayCanvas = byId<HTMLCanvasElement>("tray");
  const note = byId("core-note");
  let t = new CowTree(4, kCells, 2);
  let bad = new Set<number>();
  let fresh: number[] = []; // nodes written by the last commit, children first
  let healed = new Set<number>();
  let cursor = -1;
  let seed = 7;
  let stop = (): void => {};
  let cellBox = { cols: 16, w: 20, h: 24, pad: 8 };
  const rnd = (n: number): number => {
    seed = (Math.imul(seed, 1664525) + 1013904223) >>> 0;
    return (seed >>> 8) % n;
  };
  const say = (s: string): void => {
    note.textContent = s;
  };

  const broken = (): number[] =>
    [...t.store].filter(([, s]) => s.cells.every((c) => bad.has(c))).map(([id]) => id);

  // ---- drawing
  interface Box {
    node: Node;
    id: number;
    level: number;
    min: string;
    birth: number;
    x: number;
    y: number;
    w: number;
    h: number;
  }
  function boxes(): { all: Map<Node, Box>; roots: { name: string; node: Node }[]; levels: number } {
    const all = new Map<Node, Box>();
    const level = (n: Node): number => (n.leaf ? 0 : 1 + Math.max(...n.kids.map((k) => level(t.child(k)))));
    const min = (n: Node): string => (n.leaf ? (n.keys[0] ?? "") : min(t.child(n.kids[0]!)));
    const visit = (n: Node, id: number): void => {
      if (all.has(n)) return;
      all.set(n, { node: n, id, level: level(n), min: min(n), birth: id < 0 ? t.txg : t.store.get(id)!.birth, x: 0, y: 0, w: 0, h: 0 });
      for (const k of n.kids) visit(t.child(k), k.block);
    };
    const roots: { name: string; node: Node }[] = [];
    const top = t.top();
    if (top) {
      visit(top, t.root);
      roots.push({ name: "live", node: top });
    }
    for (const s of t.snapshots) {
      const n = t.store.get(s.root)!.node;
      visit(n, s.root);
      roots.push({ name: s.name, node: n });
    }
    return { all, roots, levels: Math.max(0, ...[...all.values()].map((b) => b.level)) + 1 };
  }

  function drawTree(p: number): void {
    const { all, roots, levels } = boxes();
    const s = surface(treeCanvas, Math.max(230, 74 + levels * 72));
    const g = s.g;
    if (!all.size) {
      label(g, "empty: add a key", s.w / 2, s.h / 2, 14);
      return;
    }
    for (let l = 0; l < levels; l++) {
      const row = [...all.values()].filter((b) => b.level === l)
        .sort((a, b) => (a.min < b.min ? -1 : a.min > b.min ? 1 : a.birth - b.birth));
      const gap = s.w / row.length;
      row.forEach((b, i) => {
        b.w = Math.min(92, gap - Math.min(8, gap * 0.18));
        b.h = 30;
        b.x = gap * (i + 0.5) - b.w / 2;
        b.y = s.h - 48 - l * 72;
      });
    }
    for (const b of all.values())
      for (const k of b.node.kids) {
        const c = all.get(t.child(k))!;
        g.strokeStyle = k.block < 0 ? iron : "rgba(42,36,29,.55)";
        g.lineWidth = k.block < 0 ? 1.6 : 1;
        g.beginPath();
        g.moveTo(b.x + b.w / 2, b.y + b.h);
        g.lineTo(c.x + c.w / 2, c.y);
        g.stroke();
      }
    const when = new Map(fresh.map((id, i) => [id, i / Math.max(1, fresh.length)]));
    for (const b of all.values()) {
      if (b.id < 0) {
        g.fillStyle = "#fffaf0";
        g.fillRect(b.x, b.y, b.w, b.h);
        g.setLineDash([4, 3]);
        g.strokeStyle = iron;
        g.lineWidth = 1.6;
        g.strokeRect(b.x, b.y, b.w, b.h);
        g.setLineDash([]);
      } else {
        rock(g, b.x, b.y, b.w, b.h, b.birth);
        g.strokeStyle = ink;
        g.lineWidth = 1;
        g.strokeRect(b.x, b.y, b.w, b.h);
        const at = when.get(b.id);
        if (at !== undefined && p >= at) {
          const left = Math.max(0, 1 - (p - at) / 0.45);
          g.strokeStyle = iron;
          g.lineWidth = 1.5 + 3 * left;
          g.strokeRect(b.x - 1 - 3 * left, b.y - 1 - 3 * left, b.w + 2 + 6 * left, b.h + 2 + 6 * left);
        }
        const cells = t.store.get(b.id)!.cells;
        const n = cells.filter((c) => bad.has(c)).length;
        if (n) crack(g, b.x, b.y, n === cells.length ? b.w : b.w / 2, b.h);
      }
      const text = b.node.leaf ? b.node.keys.join(" ") : b.node.kids.length + " children";
      const px = Math.min(12, (b.w - 6) / (text.length * 0.61));
      if (px < 7.5 && b.node.leaf && b.node.keys.length > 2) {
        // Too narrow for one line: two lines of up to two keys each.
        const two = Math.min(11, (b.w - 5) / (5 * 0.68));
        g.fillStyle = "rgba(255,250,238,.82)";
        g.fillRect(b.x + 2, b.y + 2, b.w - 4, b.h - 4);
        label(g, b.node.keys.slice(0, 2).join(" "), b.x + b.w / 2, b.y + 9.5, two);
        label(g, b.node.keys.slice(2).join(" "), b.x + b.w / 2, b.y + 21, two);
      } else if (px >= 6) {
        g.fillStyle = "rgba(255,250,238,.82)";
        const tw = text.length * px * 0.61 + 5;
        g.fillRect(b.x + b.w / 2 - tw / 2, b.y + 8, tw, 14);
        label(g, text, b.x + b.w / 2, b.y + 15.5, px);
      }
    }
    const stack = new Map<Node, number>();
    for (const r of roots) {
      const b = all.get(r.node)!;
      const i = stack.get(r.node) ?? 0;
      stack.set(r.node, i + 1);
      const x = Math.min(b.x + b.w / 2 + i * 6, s.w - 44);
      const y = b.y - 12 - i * 15;
      g.strokeStyle = ink;
      g.lineWidth = 1.2;
      g.beginPath();
      g.moveTo(x, b.y);
      g.lineTo(x, y - 8);
      g.stroke();
      g.fillStyle = r.name === "live" ? iron : copper;
      g.fillRect(x, y - 8, 40, 14);
      label(g, r.name, x + 20, y - 0.5, 10, "#fff7ea");
    }
    label(g, "leaves", 6, s.h - 8, 10, "#6a5e4e", "left");
  }

  function drawTray(p: number): void {
    const w = Math.max(200, trayCanvas.clientWidth);
    const cols = w < 420 ? 12 : 16;
    const rows = Math.ceil(kCells / cols);
    const pad = 8;
    const cw = (w - 2 * pad) / cols;
    const ch = Math.max(17, Math.min(26, cw * 0.82));
    cellBox = { cols, w: cw, h: ch, pad };
    const s = surface(trayCanvas, rows * ch + 2 * pad);
    const g = s.g;
    for (let r = 0; r < rows; r++) {
      g.fillStyle = r % 2 ? "#d8c8a2" : "#d1bf95";
      g.fillRect(pad, pad + r * ch, w - 2 * pad, ch - 1.5);
    }
    const owner = new Map<number, number>();
    for (const [id, st] of t.store) for (const c of st.cells) owner.set(c, id);
    const order = new Map(fresh.map((id, i) => [id, i / Math.max(1, fresh.length)]));
    for (let i = 0; i < kCells; i++) {
      const x = pad + (i % cols) * cw;
      const y = pad + Math.floor(i / cols) * ch;
      const id = owner.get(i);
      if (id !== undefined) {
        core(g, x, y + 1, cw, ch - 4, t.store.get(id)!.birth);
        const at = order.get(id);
        if (at !== undefined && p >= at && p < 1) {
          g.strokeStyle = iron;
          g.lineWidth = 2.4;
          g.strokeRect(x + 1.2, y + 2.2, cw - 2.4, ch - 6.4);
        }
        if (healed.has(i) && p < 1) {
          g.strokeStyle = copper;
          g.lineWidth = 3;
          g.strokeRect(x + 1.5, y + 2.5, cw - 3, ch - 7);
        }
        if (bad.has(i)) crack(g, x + 1, y + 1, cw - 2, ch - 4);
      } else if (t.cellPending(i)) {
        g.strokeStyle = "rgba(42,36,29,.5)";
        g.setLineDash([3, 2]);
        g.strokeRect(x + 2, y + 3, cw - 4, ch - 8);
        g.setLineDash([]);
      }
      if (i === cursor) {
        g.strokeStyle = copper;
        g.lineWidth = 3;
        g.strokeRect(x + 0.5, y, cw - 1, ch - 1);
      }
    }
  }

  function draw(p = 1): void {
    drawTree(p);
    drawTray(p);
  }
  function show(ms = 0): void {
    stop();
    stop = ms ? animate(ms, draw) : (draw(1), () => {});
  }

  // ---- actions
  function healAll(): { fixed: number; lost: number } {
    healed = new Set();
    for (const st of t.store.values())
      if (st.cells.some((c) => bad.has(c)) && !st.cells.every((c) => bad.has(c)))
        for (const c of st.cells) if (bad.delete(c)) healed.add(c);
    return { fixed: healed.size, lost: broken().length };
  }
  function usable(): boolean {
    if (broken().length === 0) return true;
    say("A node has lost both copies. The real file system would return an I/O error here rather than guess; start a new hole.");
    return false;
  }
  function edit(add: boolean): void {
    if (!usable()) return;
    if (t.freeCells() < 24) {
      say("The tray is nearly full. Drop a snapshot and commit to give its cells back.");
      return;
    }
    healAll();
    fresh = [];
    const keys = t.keys();
    if (add) {
      if (keys.length >= 36) return say("Thirty-six keys is as many as this section shows legibly. Remove one.");
      let k = "";
      do k = String(rnd(90) + 10);
      while (keys.includes(k));
      t.put(k);
      say(`Key ${k} added in memory. Dashed nodes are private copies of the path to it; nothing on the device has changed yet.`);
    } else {
      if (!keys.length) return say("There is nothing to remove.");
      const k = keys[rnd(keys.length)]!;
      t.del(k);
      say(`Key ${k} removed in memory. The old path is still on the device, untouched.`);
    }
    show();
  }
  function commit(quiet = false): void {
    if (!usable()) return;
    if (!t.isDirty) return say("Nothing has changed since the last commit.");
    t.flush();
    fresh = [...t.lastWritten];
    const freed = kCells - t.freeCells();
    t.commit();
    const gone = freed - (kCells - t.freeCells());
    for (const c of [...bad]) if (!t.cellUsed(c)) bad.delete(c);
    if (!quiet)
      say(`Group ${t.txg - 1} committed: ${fresh.length} node${fresh.length === 1 ? "" : "s"} written twice, leaf first and root last, ` +
        `in ${rocks[(t.txg - 1) % rocks.length]!.name}. ${gone} cell${gone === 1 ? "" : "s"} of older groups became free.`);
    show(quiet ? 0 : 1600);
  }
  function reset(): void {
    t = new CowTree(4, kCells, 2);
    bad = new Set();
    fresh = [];
    for (const k of ["12", "21", "26", "34", "41", "47", "52", "63", "69", "75", "88", "94"]) t.put(k);
    commit(true);
    t.snapshot("snap 1");
    t.put("58");
    commit(true);
    fresh = [];
    say("Two groups are on the device. The flag marked snap 1 still reaches the first one; most of it is shared.");
    show();
  }
  let named = 1;
  buttons("core", {
    put: () => edit(true),
    del: () => edit(false),
    commit: () => commit(),
    snap: () => {
      if (t.isDirty) commit(true);
      if (t.root < 0) return say("There is no root to keep.");
      if (t.snapshots.length >= 4) return say("Four snapshots is enough for this section. Drop one first.");
      t.snapshot("snap " + ++named);
      fresh = [];
      say("A snapshot is one more reference to the root. Nothing was copied.");
      show();
    },
    unsnap: () => {
      if (!t.snapshots.length) return say("There are no snapshots.");
      const name = t.snapshots[0]!.name;
      const before = t.store.size;
      t.dropSnapshot(0);
      const n = before - t.store.size;
      t.commit();
      fresh = [];
      for (const c of [...bad]) if (!t.cellUsed(c)) bad.delete(c);
      say(`${name} dropped: ${n} node${n === 1 ? "" : "s"} had no other reference and gave back ${2 * n} cells.`);
      show();
    },
    read: () => {
      fresh = [];
      const r = healAll();
      say(r.lost
        ? `${r.lost} node${r.lost === 1 ? " has" : "s have"} lost both copies: the checksum held by the parent matches neither, so the read fails. ${r.fixed} cells were healed elsewhere.`
        : r.fixed
          ? `${r.fixed} cracked cell${r.fixed === 1 ? "" : "s"} found by checksum and rewritten from the other copy.`
          : `${t.store.size} nodes read, all checksums match.`);
      show(1400);
    },
    reset,
  });
  grid(trayCanvas, () => ({ cols: cellBox.cols, count: kCells }),
    (x, y) => {
      const cx = Math.floor((x - cellBox.pad) / cellBox.w);
      const cy = Math.floor((y - cellBox.pad) / cellBox.h);
      const i = cy * cellBox.cols + cx;
      return cx >= 0 && cx < cellBox.cols && i >= 0 && i < kCells ? i : -1;
    },
    (i) => {
      cursor = i;
      draw(1);
    },
    (i) => {
      if (document.activeElement === trayCanvas && cursor >= 0) cursor = i;
      const hit = [...t.store].find(([, st]) => st.cells.includes(i));
      if (!hit) say("That cell holds nothing in use. Damage there is harmless.");
      else {
        bad.add(i);
        const both = hit[1].cells.every((c) => bad.has(c));
        const n = hit[1].node;
        say(both
          ? "Both copies of that node are cracked. Read everything to see it refused."
          : `Cracked one copy of ${n.leaf ? "the leaf " + n.keys.join(" ") : "an internal node"}. The other copy is intact.`);
      }
      show();
    });
  reset();
  onResize(treeCanvas, () => draw(1));
  onResize(trayCanvas, () => draw(1));
}
