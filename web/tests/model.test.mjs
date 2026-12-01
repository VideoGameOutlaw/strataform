// The browser model against recorded runs of the C++ implementation (tests/recorded.json,
// produced by `strataform trace`). Run with: node --test web/tests/
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import test from "node:test";
import { CowTree } from "../src/cow.ts";
import { possible, recover, scenario } from "../src/crash.ts";
import { ExtentMap } from "../src/extents.ts";
import { crc32c, encode, inv, mul, reconstruct } from "../src/gf.ts";
import { StripePool } from "../src/stripe.ts";

const rec = JSON.parse(readFileSync(new URL("./recorded.json", import.meta.url), "utf8"));
const bytes = (h) => Uint8Array.from(h.match(/../g).map((x) => parseInt(x, 16)));

test("parity and checksums equal the C++ ones", () => {
  assert.equal(crc32c(new TextEncoder().encode("123456789")), 0xe3069283);
  for (const v of rec.parity) {
    const data = v.data.map(bytes);
    assert.equal(crc32c(data[0]), v.crc);
    assert.deepEqual(encode(data, v.parity.length), v.parity.map(bytes));
  }
  for (let a = 1; a < 256; a++) assert.equal(mul(a, inv(a)), 1);
});

test("every tolerable erasure is rebuilt and no more", () => {
  for (const v of rec.parity) {
    const all = [...v.data, ...v.parity].map(bytes);
    for (let mask = 0; mask < 1 << all.length; mask++) {
      const have = all.map((_, i) => !((mask >> i) & 1));
      const lost = have.filter((h) => !h).length;
      const cols = all.map((c, i) => (have[i] ? c.slice() : new Uint8Array(c.length)));
      assert.equal(reconstruct(cols, have, v.k), lost <= v.parity.length);
      if (lost <= v.parity.length) assert.deepEqual(cols, all);
    }
  }
});

test("copy-on-write trees match recorded shapes, writes and reference counts", () => {
  let steps = 0;
  for (const run of rec.trees) {
    const t = new CowTree(run.fanout);
    for (const s of run.steps) {
      for (const [op, key] of s.ops) op === "put" ? t.put(key) : t.del(key);
      assert.equal(t.flush(), s.written, `nodes written at step ${steps}`);
      if (s.snap === "take") t.snapshot("s");
      if (s.snap === "drop") t.dropSnapshot(0);
      assert.deepEqual(t.shape(), s.tree);
      assert.deepEqual(t.refHistogram(), s.refs);
      assert.equal(t.store.size, s.live);
      t.commit();
      steps++;
    }
  }
  assert.equal(steps, 360);
});

test("snapshots never change and all cells come back", () => {
  const t = new CowTree(4, 600, 2);
  const frozen = [];
  let x = 12345;
  const rnd = (n) => (x = (Math.imul(x, 1103515245) + 12345) >>> 0) % n;
  for (let i = 0; i < 300; i++) {
    const k = "k" + String(rnd(50)).padStart(2, "0");
    rnd(3) ? t.put(k) : t.del(k);
    if (rnd(3) === 0) t.flush(), t.commit();
    if (rnd(25) === 0 && !t.isDirty && t.root >= 0) t.snapshot("s"), frozen.push(t.keys().join());
    t.snapshots.forEach((s, j) => assert.equal(t.keys(s.root).join(), frozen[j]));
    const owners = [...t.store.values()].flatMap((s) => s.cells);
    assert.equal(new Set(owners).size, owners.length, "a cell belongs to one block");
  }
  while (t.snapshots.length) t.dropSnapshot(0);
  for (const k of t.keys()) t.del(k);
  t.flush();
  t.commit();
  assert.equal(t.freeCells(), 600);
});

test("crash outcomes equal those of the real recovery code", () => {
  let masks = 0;
  for (const e of rec.crash.flatMap((c) => c.epochs)) {
    const before = e.outcome[0];
    const after = e.outcome[e.outcome.length - 1];
    e.outcome.forEach((got, m) => {
      assert.equal(recover(e.writes, m, before, after), got, JSON.stringify(e.writes) + " subset " + m);
      masks++;
    });
  }
  assert.ok(masks > 150, String(masks));
  // The recorded runs include the planted missing flush, whose image cannot always be mounted.
  assert.ok(rec.crash[1].epochs.some((e) => e.outcome.includes(-1)));
  assert.ok(rec.crash[0].epochs.every((e) => !e.outcome.includes(-1)));
});

test("the scenario on the page is safe as built and unsafe without the flush", () => {
  const ok = scenario(false);
  ok.steps.forEach((_, s) => possible(ok, s).forEach((p) => assert.ok(p.outcome.allowed && p.outcome.state >= 0)));
  const bad = scenario(true);
  assert.ok(possible(bad, 2).some((p) => p.outcome.state === -1));
});

test("defragmentation keeps content, sharing and exclusivity", () => {
  const m = new ExtentMap(120);
  m.create("a", 20), m.create("b", 14);
  m.takeSnapshot();
  for (let i = 0; i < 25; i++) m.overwrite(i % 2, (i * 7) % 14, (i * 37) % 120);
  const order = m.files.map((f) => f.pieces.map((p) => p.id).join());
  const held = m.at.size;
  const before = m.fragments();
  assert.ok(m.defrag() > 0);
  assert.ok(m.fragments() < before);
  assert.deepEqual(m.files.map((f) => f.pieces.map((p) => p.id).join()), order);
  assert.equal(m.at.size, held);
  assert.equal(new Set(m.at.values()).size, held);
  m.dropSnapshot();
  assert.equal(m.at.size, 34);
});

test("a stripe pool heals up to its parity and reports loss beyond it", () => {
  for (let lost = 0; lost <= 3; lost++) {
    const p = new StripePool(5, 6, 2);
    const data = [1, 2, 3].map((s) => Uint8Array.from({ length: 16 }, (_, i) => (i * 37 + s * 91) & 255));
    assert.ok(p.write(data));
    const before = p.stripes[0].cols.map((c) => p.media[c.dev][c.row].slice());
    for (let i = 0; i < lost; i++) p.corrupt(p.stripes[0].cols[i].dev, p.stripes[0].cols[i].row, i * 5 + 3);
    assert.equal(p.read(0), lost === 0 ? "verified" : lost <= 2 ? "healed" : "lost");
    if (lost <= 2) assert.deepEqual(p.stripes[0].cols.map((c) => p.media[c.dev][c.row]), before);
  }
});
