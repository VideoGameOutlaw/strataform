// Runs the whole page against a stub DOM: every control is pressed at two widths, every canvas
// must be drawn on, and no drawing call may receive a non-finite coordinate. This is not a
// substitute for a browser (tests/page.mjs), but it needs none.
import assert from "node:assert/strict";
import test from "node:test";

function stubPage(width) {
  const errors = [];
  const els = new Map();
  let now = 0;
  const queue = [];
  class El {
    constructor(tag = "div", id = "") {
      Object.assign(this, { tag, id, style: {}, dataset: {}, children: [], listeners: {}, value: "0", checked: false, calls: 0, textContent: "" });
      this.clientWidth = width;
      this.width = this.height = 0;
    }
    addEventListener(n, f) {
      (this.listeners[n] ??= []).push(f);
    }
    fire(n, e = {}) {
      for (const f of this.listeners[n] ?? []) f({ preventDefault() {}, ...e });
    }
    append(...c) {
      this.children.push(...c);
    }
    replaceChildren(...c) {
      this.children = c;
    }
    getBoundingClientRect() {
      return { left: 0, top: 0 };
    }
    querySelector() {
      return (this.boxes ??= new El());
    }
    querySelectorAll() {
      return this.buttons ?? [];
    }
    createTHead() {
      return new El();
    }
    createTBody() {
      return new El();
    }
    insertRow() {
      return new El();
    }
    insertCell() {
      return new El();
    }
    getContext() {
      const el = this;
      return (this.ctx ??= new Proxy({}, {
        get: (t, k) => k in t ? t[k] : k === "createLinearGradient" ? () => ({ addColorStop() {} }) : (...a) => {
          el.calls++;
          a.forEach((v) => typeof v === "number" && !Number.isFinite(v) && errors.push(`${String(k)}(${a})`));
        },
        set: (t, k, v) => ((t[k] = v), true),
      }));
    }
  }
  const sections = {
    core: ["put", "del", "commit", "snap", "unsnap", "read", "reset"],
    boreholes: ["hit", "device", "scrub", "fresh"],
    quarry: ["scatter", "keep", "forget", "dress", "again"],
  };
  const get = (id) => {
    if (!els.has(id)) els.set(id, new El("x", id));
    return els.get(id);
  };
  for (const [s, acts] of Object.entries(sections))
    get(s).buttons = acts.map((a) => Object.assign(new El("button"), { dataset: { do: a } }));
  globalThis.document = { getElementById: get, createElement: (t) => new El(t), createTextNode: (t) => t, activeElement: null };
  globalThis.window = { devicePixelRatio: 2, matchMedia: () => ({ matches: false }), addEventListener() {} };
  globalThis.performance.now = () => now;
  globalThis.requestAnimationFrame = (f) => queue.push(f);
  // Three frames a second, like a throttled background tab.
  const settle = () => {
    for (let i = 0; i < 12; i++) {
      now += 333;
      for (const f of queue.splice(0)) f(now);
    }
  };
  return { get, errors, settle, sections };
}

for (const width of [375, 1024])
  test(`every control works at ${width}px`, async () => {
    const p = stubPage(width);
    const { startCore } = await import("../src/coreview.ts");
    const { startHoles } = await import("../src/holes.ts");
    const { startPlug } = await import("../src/plug.ts");
    const { startFace } = await import("../src/face.ts");
    startCore(), startHoles(), startPlug(), startFace();
    const canvases = ["tree", "tray", "holes", "timeline", "face"];
    for (const c of canvases) assert.ok(p.get(c).calls > 20, c + " is drawn before any interaction");
    for (let round = 0; round < 60; round++)
      for (const s of Object.keys(p.sections))
        for (const [i, b] of p.get(s).buttons.entries()) if ((round * 7 + i * 3) % 4 === 0) b.fire("click"), p.settle();
    for (const id of ["tray", "holes"]) {
      const c = p.get(id);
      c.fire("focus");
      for (const key of ["ArrowRight", "ArrowDown", "Enter", "ArrowLeft", "ArrowUp", " "]) c.fire("keydown", { key });
      for (let i = 0; i < 40; i++) c.fire("click", { clientX: 12 + i * 8, clientY: 12 + i * 6 });
      c.fire("blur");
    }
    for (const b of p.get("core").buttons.filter((x) => x.dataset.do === "read")) b.fire("click"), p.settle();
    for (const bug of [false, true]) {
      p.get("noflush").checked = bug;
      p.get("noflush").fire("change");
      for (let v = 0; v < 4; v++) {
        p.get("moment").value = String(v);
        p.get("moment").fire("input");
        assert.ok(p.get("verdict").children[0].textContent.length > 5);
      }
    }
    for (const id of ["core-note", "holes-note", "face-note"]) assert.ok(p.get(id).textContent.length > 10);
    assert.deepEqual(p.errors.slice(0, 5), []);
  });
