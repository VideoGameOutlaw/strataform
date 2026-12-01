// Section 3: choose an instant, choose what survived, see what recovery makes of it.
import { possible, recover, scenario, type Scenario } from "./crash.ts";
import { byId, copper, ink, iron, label, onResize, rock, surface } from "./pen.ts";

const tint = { log: 2, tree: 0, uber: 3 };

export function startPlug(): void {
  const canvas = byId<HTMLCanvasElement>("timeline");
  const moment = byId<HTMLInputElement>("moment");
  const noflush = byId<HTMLInputElement>("noflush");
  const boxes = byId("survivors").querySelector<HTMLElement>(".boxes")!;
  const verdict = byId("verdict");
  const table = byId("table");
  let sc: Scenario = scenario(false);
  let mask = 0;

  const step = (): number => Math.min(Number(moment.value), sc.steps.length - 1);

  function draw(): void {
    const w = Math.max(200, canvas.clientWidth);
    const narrow = w < 560;
    const rowH = narrow ? 74 : 58;
    const s = surface(canvas, sc.steps.length * rowH + 14);
    const g = s.g;
    const cut = step();
    sc.steps.forEach((st, r) => {
      const y = 8 + r * rowH;
      const left = narrow ? 8 : 92;
      const top = narrow ? y + 18 : y + 8;
      label(g, "epoch " + (r + 1), 8, narrow ? y + 8 : y + 24, 11, r > cut ? "#a59a84" : ink, "left");
      const gap = 5;
      const bw = Math.min(150, (w - left - 10) / Math.max(st.writes.length, 2) - gap);
      st.writes.forEach((wr, i) => {
        const x = left + i * (bw + gap);
        const state = r < cut ? 1 : r > cut ? 0 : (mask >> i) & 1;
        if (state) rock(g, x, top, bw, 30, tint[wr.kind]);
        else {
          g.fillStyle = "#fbf6ea";
          g.fillRect(x, top, bw, 30);
        }
        g.strokeStyle = r > cut ? "#c9bda2" : ink;
        g.lineWidth = 1.2;
        if (!state) g.setLineDash([4, 3]);
        g.strokeRect(x, top, bw, 30);
        g.setLineDash([]);
        const px = Math.min(11, (bw - 8) / (wr.label.length * 0.61));
        g.fillStyle = "rgba(255,250,238,.85)";
        const tw = wr.label.length * px * 0.61 + 4;
        g.fillRect(x + bw / 2 - tw / 2, top + 8, tw, 14);
        label(g, wr.label, x + bw / 2, top + 15.5, px, r > cut ? "#a59a84" : ink);
      });
      const end = top + 39;
      if (r === cut) {
        g.strokeStyle = iron;
        g.lineWidth = 2.5;
        g.beginPath();
        for (let x = 6, up = 0; x < w - 6; x += 9, up ^= 1) up ? g.lineTo(x, end - 3) : x === 6 ? g.moveTo(x, end + 3) : g.lineTo(x, end + 3);
        g.stroke();
      } else {
        g.strokeStyle = r < cut ? copper : "#c9bda2";
        g.lineWidth = r < cut ? 2 : 1;
        g.beginPath();
        g.moveTo(left, end);
        g.lineTo(w - 8, end);
        g.stroke();
        if (st.promises) {
          const text = "flush, then " + st.promises;
          const px = Math.min(10, (w - left - 20) / (text.length * 0.61));
          const tw = text.length * px * 0.61 + 8;
          g.fillStyle = "#f5efdf";
          g.fillRect(w - 10 - tw, end - 7, tw + 10, 14);
          label(g, text, w - 14, end, px, r < cut ? copper : "#a59a84", "right");
        }
      }
    });
  }

  function judge(): void {
    const s = step();
    const kinds = sc.steps[s]!.writes.map((x) => x.kind);
    const r = recover(kinds, mask, Math.min(s, 2), Math.min(s + 1, 2));
    const promised = sc.steps.slice(0, s).map((x) => x.promises).filter(Boolean).pop() ?? "nothing yet";
    verdict.className = "verdict " + (r >= 0 ? "ok" : "bad");
    verdict.replaceChildren();
    const head = document.createElement("strong");
    head.textContent = r >= 0 ? "Recovers to: " + sc.states[r] : "The pool cannot be mounted";
    const why = document.createElement("span");
    why.textContent = r >= 0
      ? `Last promise to the program: ${promised}. ` + (s === 0 && r === 0 ? "The first fsync had not returned, so the old report is correct." : "Nothing promised was lost and nothing is half done.")
      : "An uberblock survived but a block it points at did not. Its checksum exposes this, yet the older roots are no help if recovery trusts the newest one.";
    verdict.append(head, why);
  }

  function summary(): void {
    const s = step();
    const rows = possible(sc, s);
    const total = rows.reduce((n, r) => n + r.count, 0);
    const t = document.createElement("table");
    const head = t.createTHead().insertRow();
    for (const h of [`All ${total} subsets of epoch ${s + 1}`, "Subsets", "Allowed"]) {
      const th = document.createElement("th");
      th.scope = "col";
      th.textContent = h;
      head.append(th);
    }
    const body = t.createTBody();
    for (const r of rows) {
      const tr = body.insertRow();
      tr.insertCell().textContent = r.outcome.state < 0 ? "cannot be mounted" : sc.states[r.outcome.state]!;
      tr.insertCell().textContent = String(r.count);
      tr.insertCell().textContent = r.outcome.allowed ? "yes" : "no, this is the bug";
    }
    table.replaceChildren(t);
  }

  function choose(): void {
    const s = step();
    const n = sc.steps[s]!.writes.length;
    mask = Math.floor(0.5 * (1 << n)) & ((1 << n) - 1);
    boxes.replaceChildren();
    sc.steps[s]!.writes.forEach((wr, i) => {
      const l = document.createElement("label");
      l.className = "check";
      const c = document.createElement("input");
      c.type = "checkbox";
      c.checked = Boolean((mask >> i) & 1);
      c.addEventListener("change", () => {
        mask ^= 1 << i;
        draw();
        judge();
      });
      l.append(c, document.createTextNode(wr.label));
      boxes.append(l);
    });
    draw();
    judge();
    summary();
  }
  moment.addEventListener("input", choose);
  noflush.addEventListener("change", () => {
    sc = scenario(noflush.checked);
    moment.max = String(sc.steps.length - 1);
    choose();
  });
  moment.max = String(sc.steps.length - 1);
  choose();
  onResize(canvas, draw);
}
