// Section 2: variable-width parity stripes over five devices.
import { animate, buttons, byId, copper, core, crack, grid, ink, label, onResize, surface } from "./pen.ts";
import { StripePool } from "./stripe.ts";

const kDevices = 5;
const kRows = 11;

export function startHoles(): void {
  const canvas = byId<HTMLCanvasElement>("holes");
  const note = byId("holes-note");
  let pool = new StripePool(kDevices, kRows, 2);
  let cursor = -1;
  let glow = new Map<number, number>(); // cell -> when in the scrub it was healed
  let lost = new Set<number>();
  let seed = 3;
  let box = { left: 30, top: 30, w: 50, h: 26 };
  let stop = (): void => {};
  const rnd = (n: number): number => {
    seed = (Math.imul(seed, 1664525) + 1013904223) >>> 0;
    return (seed >>> 9) % n;
  };
  const say = (s: string): void => {
    note.textContent = s;
  };

  function draw(p = 1): void {
    const w = Math.max(200, canvas.clientWidth);
    const ch = w < 480 ? 27 : 30;
    const s = surface(canvas, kRows * ch + 44);
    const g = s.g;
    const left = 30;
    const pitch = (w - left - 8) / kDevices;
    const cw = Math.min(150, pitch - 8);
    box = { left, top: 30, w: pitch, h: ch };
    for (let r = 0; r <= kRows; r++) {
      const y = 30 + r * ch;
      g.strokeStyle = "rgba(42,36,29,.5)";
      g.lineWidth = 1;
      g.beginPath();
      g.moveTo(20, y);
      g.lineTo(left - 3, y);
      g.stroke();
      if (r < kRows && r % 2 === 0) label(g, String(r * 4), 18, y, 9, "#6a5e4e", "right");
    }
    for (let d = 0; d < kDevices; d++) {
      const x = left + d * pitch + (pitch - cw) / 2;
      label(g, (w < 480 ? "dev " : "device ") + d, x + cw / 2, 14, 11);
      g.fillStyle = "#d8c8a2";
      g.fillRect(x, 30, cw, kRows * ch);
      for (let r = 0; r < kRows; r++) {
        const y = 30 + r * ch;
        const i = pool.stripeAt(d, r);
        if (i < 0) continue;
        const st = pool.stripes[i]!;
        const ci = st.cols.findIndex((c) => c.dev === d && c.row === r);
        core(g, x, y, cw, ch - 1, i);
        const par = ci >= st.k;
        if (par) {
          g.save();
          g.beginPath();
          g.rect(x, y, cw, ch - 1);
          g.clip();
          g.strokeStyle = "rgba(42,36,29,.55)";
          g.lineWidth = 1.2;
          g.beginPath();
          for (let k = -ch; k < cw; k += 7) {
            g.moveTo(x + k, y);
            g.lineTo(x + k + ch, y + ch);
          }
          g.stroke();
          g.restore();
        }
        const text = String.fromCharCode(65 + (i % 26)) + (par ? (ci === st.k ? "p" : "q") : ci + 1);
        g.fillStyle = "rgba(255,250,238,.86)";
        g.fillRect(x + cw / 2 - 12, y + ch / 2 - 8, 24, 15);
        label(g, text, x + cw / 2, y + ch / 2 + 0.5, 11);
        const cell = r * kDevices + d;
        if (!pool.good(st.cols[ci]!)) crack(g, x, y, cw, ch - 1);
        const at = glow.get(cell);
        if (at !== undefined && p >= at && p < 1) {
          g.strokeStyle = copper;
          g.lineWidth = 3.5;
          g.strokeRect(x + 2, y + 2, cw - 4, ch - 5);
        }
        if (lost.has(i)) {
          g.strokeStyle = "#a8431f";
          g.lineWidth = 3;
          g.strokeRect(x + 1.5, y + 1.5, cw - 3, ch - 4);
        }
      }
      g.strokeStyle = ink;
      g.lineWidth = 1.4;
      g.strokeRect(x, 30, cw, kRows * ch);
      if (cursor >= 0 && cursor % kDevices === d) {
        g.strokeStyle = copper;
        g.lineWidth = 3;
        g.strokeRect(x - 2, 30 + Math.floor(cursor / kDevices) * ch - 1, cw + 4, ch + 1);
      }
    }
  }
  function show(ms = 0): void {
    stop();
    stop = ms ? animate(ms, draw) : (draw(1), () => {});
  }

  function scrub(): void {
    glow = new Map();
    lost = new Set();
    let healed = 0;
    pool.stripes.forEach((st, i) => {
      const before = st.cols.map((c) => pool.good(c));
      const r = pool.read(i);
      if (r === "lost") lost.add(i);
      if (r === "healed")
        st.cols.forEach((c, x) => {
          if (!before[x]) {
            glow.set(c.row * kDevices + c.dev, (i / pool.stripes.length) * 0.8);
            healed++;
          }
        });
    });
    const names = [...lost].map((i) => String.fromCharCode(65 + i)).join(", ");
    say(lost.size
      ? `${healed} columns rebuilt. Extent${lost.size > 1 ? "s" : ""} ${names} lost more than two columns: unrecoverable, and reported as such.`
      : healed
        ? `${healed} bad columns found by checksum, solved for from the survivors and written back.`
        : "Every column of every extent matches its checksum.");
    show(1500);
  }
  function smash(cells: number[]): number {
    let n = 0;
    for (const c of cells) if (pool.corrupt(c % kDevices, Math.floor(c / kDevices), rnd(997))) n++;
    lost = new Set();
    glow = new Map();
    return n;
  }
  function fresh(): void {
    pool = new StripePool(kDevices, kRows, 2);
    lost = new Set();
    glow = new Map();
    for (let i = 0; i < 26; i++) {
      const k = 1 + rnd(3);
      const data = Array.from({ length: k }, () => Uint8Array.from({ length: 16 }, () => rnd(256)));
      if (!pool.write(data)) break;
    }
    const data = pool.stripes.reduce((n, s) => n + s.k, 0);
    const all = pool.stripes.reduce((n, s) => n + s.cols.length, 0);
    say(`${pool.stripes.length} extents of one to three data columns. ${data} of ${all} cells hold data; the rest is parity. ` +
      "One-column extents end up as three-way mirrors, wide ones are cheaper.");
    show();
  }
  buttons("boreholes", {
    hit: () => {
      const n = smash([0, 1, 2].map(() => rnd(kDevices * kRows)));
      say(`${n} cells hit. Scrub to see whether any extent lost more than it can afford.`);
      show();
    },
    device: () => {
      const d = rnd(kDevices);
      smash(Array.from({ length: kRows }, (_, r) => r * kDevices + d));
      say(`Every cell of device ${d} is gone. Each extent lost one column at most, because no extent uses a device twice.`);
      show();
    },
    scrub,
    fresh,
  });
  grid(canvas, () => ({ cols: kDevices, count: kDevices * kRows }),
    (x, y) => {
      const d = Math.floor((x - box.left) / box.w);
      const r = Math.floor((y - box.top) / box.h);
      return d >= 0 && d < kDevices && r >= 0 && r < kRows ? r * kDevices + d : -1;
    },
    (i) => {
      cursor = i;
      draw(1);
    },
    (i) => {
      const s = pool.stripeAt(i % kDevices, Math.floor(i / kDevices));
      if (smash([i])) {
        const bad = pool.stripes[s]!.cols.filter((c) => !pool.good(c)).length;
        say(`Extent ${String.fromCharCode(65 + s)} now has ${bad} bad column${bad === 1 ? "" : "s"}: ` +
          (bad <= 2 ? "still recoverable." : "beyond its two parities."));
      } else say("That part of the hole is empty.");
      show();
    });
  fresh();
  onResize(canvas, () => draw(1));
}
