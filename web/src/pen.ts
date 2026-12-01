// Drawing helpers: sharp canvases, rock patterns and cracks.
export interface Surface {
  g: CanvasRenderingContext2D;
  w: number;
  h: number;
}

export function byId<T extends HTMLElement>(id: string): T {
  const e = document.getElementById(id);
  if (!e) throw new Error("missing element " + id);
  return e as T;
}

/** Sizes the canvas for the device and returns a context in CSS pixels. */
export function surface(c: HTMLCanvasElement, height: number): Surface {
  const w = Math.max(200, Math.round(c.clientWidth || c.parentElement?.clientWidth || 320));
  const ratio = Math.min(3, window.devicePixelRatio || 1);
  c.style.height = height + "px";
  const pw = Math.round(w * ratio);
  const ph = Math.round(height * ratio);
  if (c.width !== pw) c.width = pw;
  if (c.height !== ph) c.height = ph;
  const g = c.getContext("2d")!;
  g.setTransform(ratio, 0, 0, ratio, 0, 0);
  g.clearRect(0, 0, w, height);
  return { g, w, h: height };
}

export const ink = "#2a241d";
export const iron = "#a8431f";
export const copper = "#3f6a60";
export const mono = 'ui-monospace, "SF Mono", Menlo, Consolas, monospace';

interface Rock {
  name: string;
  base: string;
  mark: (g: CanvasRenderingContext2D, w: number, h: number) => void;
}
const dots = (step: number, r: number) => (g: CanvasRenderingContext2D, w: number, h: number): void => {
  for (let y = step / 2, odd = 0; y < h; y += step, odd ^= 1)
    for (let x = (odd ? step : step / 2) / 1; x < w; x += step) {
      g.beginPath();
      g.arc(x, y, r, 0, 7);
      g.fill();
    }
};
const lines = (fn: (g: CanvasRenderingContext2D, w: number, h: number) => void) =>
  (g: CanvasRenderingContext2D, w: number, h: number): void => {
    g.beginPath();
    fn(g, w, h);
    g.stroke();
  };
const seg = (g: CanvasRenderingContext2D, x1: number, y1: number, x2: number, y2: number): void => {
  g.moveTo(x1, y1);
  g.lineTo(x2, y2);
};
export const rocks: Rock[] = [
  { name: "sandstone", base: "#dcb26b", mark: dots(6, 0.8) },
  { name: "limestone", base: "#b9c6c4", mark: lines((g, w, h) => {
    for (let y = 6, o = 0; y < h + 6; y += 6, o ^= 1) {
      seg(g, 0, y, w, y);
      for (let x = o ? 5 : 11; x < w; x += 12) seg(g, x, y - 6, x, y);
    }
  }) },
  { name: "red bed", base: "#c97b56", mark: lines((g, w, h) => {
    for (let y = 4, o = 0; y < h; y += 5, o ^= 1) for (let x = o ? 1 : 5; x < w; x += 9) seg(g, x, y, x + 5, y);
  }) },
  { name: "greenstone", base: "#8fae97", mark: lines((g, w, h) => {
    for (let y = 3; y < h; y += 8) for (let x = 2; x < w; x += 8) seg(g, x, y, x + 2, y + 3), seg(g, x + 2, y + 3, x + 4, y);
  }) },
  { name: "granite", base: "#dba894", mark: lines((g, w, h) => {
    for (let y = 5, o = 0; y < h; y += 8, o ^= 1) for (let x = o ? 8 : 4; x < w; x += 9) seg(g, x - 2, y, x + 2, y), seg(g, x, y - 2, x, y + 2);
  }) },
  { name: "slate", base: "#8c9aa6", mark: lines((g, w, h) => {
    for (let x = -h; x < w; x += 5) seg(g, x, h, x + h, 0);
  }) },
  { name: "conglomerate", base: "#d3c191", mark: lines((g, w, h) => {
    for (let y = 5, o = 0; y < h; y += 9, o ^= 1)
      for (let x = o ? 9 : 4; x < w; x += 10) g.moveTo(x + 2.6, y), g.arc(x, y, 2.6, 0, 7);
  }) },
  { name: "dolomite", base: "#e3cfb4", mark: lines((g, w, h) => {
    for (let y = 7, o = 0; y < h + 7; y += 7, o ^= 1) {
      seg(g, 0, y, w, y);
      for (let x = o ? 4 : 9; x < w; x += 10) seg(g, x, y, x + 3, y - 7);
    }
  }) },
];

export function rock(g: CanvasRenderingContext2D, x: number, y: number, w: number, h: number, kind: number): void {
  const r = rocks[((kind % rocks.length) + rocks.length) % rocks.length]!;
  g.save();
  g.beginPath();
  g.rect(x, y, w, h);
  g.clip();
  g.fillStyle = r.base;
  g.fillRect(x, y, w, h);
  g.translate(x, y);
  g.fillStyle = g.strokeStyle = "rgba(42,36,29,.38)";
  g.lineWidth = 0.8;
  r.mark(g, w, h);
  g.restore();
}

/** A piece of core: rock with the shading of a cylinder lying on its side. */
export function core(g: CanvasRenderingContext2D, x: number, y: number, w: number, h: number, kind: number): void {
  rock(g, x, y, w, h, kind);
  const s = g.createLinearGradient(0, y, 0, y + h);
  s.addColorStop(0, "rgba(42,36,29,.28)");
  s.addColorStop(0.3, "rgba(255,250,235,.28)");
  s.addColorStop(1, "rgba(42,36,29,.34)");
  g.fillStyle = s;
  g.fillRect(x, y, w, h);
  g.strokeStyle = ink;
  g.lineWidth = 0.8;
  g.strokeRect(x + 0.4, y + 0.4, w - 0.8, h - 0.8);
}

export function crack(g: CanvasRenderingContext2D, x: number, y: number, w: number, h: number): void {
  g.save();
  g.strokeStyle = iron;
  g.lineWidth = Math.max(2, Math.min(w, h) / 9);
  g.lineJoin = "miter";
  g.beginPath();
  g.moveTo(x + w * 0.2, y);
  g.lineTo(x + w * 0.55, y + h * 0.35);
  g.lineTo(x + w * 0.36, y + h * 0.58);
  g.lineTo(x + w * 0.78, y + h);
  g.moveTo(x + w * 0.55, y + h * 0.35);
  g.lineTo(x + w, y + h * 0.2);
  g.stroke();
  g.restore();
}

export function label(g: CanvasRenderingContext2D, s: string, x: number, y: number, px: number, color = ink,
                      align: CanvasTextAlign = "center"): void {
  g.font = `600 ${px}px ${mono}`;
  g.textAlign = align;
  g.textBaseline = "middle";
  g.fillStyle = color;
  g.fillText(s, x, y);
}

/** Redraws when the canvas changes width. */
export function onResize(c: HTMLCanvasElement, draw: () => void): void {
  let last = 0;
  const check = (): void => {
    if (c.clientWidth && c.clientWidth !== last) {
      last = c.clientWidth;
      draw();
    }
  };
  if ("ResizeObserver" in window) new ResizeObserver(check).observe(c);
  window.addEventListener("resize", check);
}

/** Calls draw(progress) until `ms` have passed. Time based, so a throttled tab simply skips. */
export function animate(ms: number, draw: (t: number) => void): () => void {
  const still = window.matchMedia("(prefers-reduced-motion: reduce)").matches;
  const start = performance.now();
  let on = !still;
  draw(still ? 1 : 0);
  const tick = (): void => {
    if (!on) return;
    const t = Math.min(1, (performance.now() - start) / ms);
    draw(t);
    if (t < 1) requestAnimationFrame(tick);
  };
  if (on) requestAnimationFrame(tick);
  return () => {
    on = false;
  };
}

export function buttons(section: string, actions: Record<string, () => void>): void {
  byId(section).querySelectorAll<HTMLButtonElement>("button[data-do]").forEach((b) => {
    const act = actions[b.dataset["do"] ?? ""];
    if (act) b.addEventListener("click", act);
  });
}

/** Pointer and arrow-key selection on a grid canvas. */
export function grid(c: HTMLCanvasElement, geometry: () => { cols: number; count: number },
                     at: (x: number, y: number) => number, move: (i: number) => void, act: (i: number) => void): void {
  let cur = 0;
  c.addEventListener("click", (e) => {
    const r = c.getBoundingClientRect();
    const i = at(e.clientX - r.left, e.clientY - r.top);
    if (i >= 0) {
      cur = i;
      act(i);
    }
  });
  c.addEventListener("focus", () => move(cur));
  c.addEventListener("blur", () => move(-1));
  c.addEventListener("keydown", (e) => {
    const { cols, count } = geometry();
    const step: Record<string, number> = { ArrowLeft: -1, ArrowRight: 1, ArrowUp: -cols, ArrowDown: cols };
    if (e.key in step) {
      const n = cur + step[e.key]!;
      if (n >= 0 && n < count) cur = n;
      move(cur);
      e.preventDefault();
    } else if (e.key === "Enter" || e.key === " ") {
      act(cur);
      e.preventDefault();
    }
  });
}
