// Which states can a power cut leave behind? The same rules the C++ recovery code implements:
// tree blocks matter only through an uberblock, one intact uberblock copy publishes its group,
// and a log record counts only if all of its blocks are there.
export type Kind = "tree" | "log" | "uber";
export interface Write {
  kind: Kind;
  label: string;
}
export interface Step {
  writes: Write[]; // in flight together, until the next flush
  promises: string; // what the program was told once that flush returned
}
export interface Outcome {
  state: number; // index of the recovered state, -1 when the image cannot be mounted
  allowed: boolean;
}

/** State after a crash in an epoch whose surviving writes are the set bits of `mask`. */
export function recover(writes: Kind[], mask: number, before: number, after: number): number {
  const alive = (k: Kind): boolean[] =>
    writes.map((w, i) => (w === k ? (mask >> i) & 1 : -1)).filter((v) => v >= 0).map((v) => v === 1);
  const uber = alive("uber");
  const log = alive("log");
  const tree = alive("tree");
  // An uberblock in flight together with its tree is the planted bug: it may point at nothing.
  if (uber.some(Boolean)) return tree.every(Boolean) ? after : -1;
  if (log.length > 0 && log.every(Boolean)) return after;
  return before;
}

export interface Scenario {
  title: string;
  steps: Step[];
  states: string[]; // visible state after each step, states[0] before any
}

export function scenario(skipFlush: boolean): Scenario {
  const tree = (names: string[]): Write[] => names.map((label) => ({ kind: "tree", label }));
  const uber: Write[] = [
    { kind: "uber", label: "ring A" },
    { kind: "uber", label: "ring B" },
  ];
  const commit = (names: string[], what: string): Step[] =>
    skipFlush
      ? [{ writes: [...tree(names), ...uber], promises: what }]
      : [
          { writes: tree(names), promises: "" },
          { writes: uber, promises: what },
        ];
  return {
    title: skipFlush ? "with the flush before the uberblock removed" : "as implemented",
    states: ["the old report", "the old report and a complete draft", "the new report"],
    steps: [
      { writes: [{ kind: "log", label: "log: write draft" }], promises: "fsync(draft) returned" },
      { writes: [{ kind: "log", label: "log: rename" }], promises: "fsync(directory) returned" },
      ...commit(["leaf", "inner", "root", "space map"], "sync() returned"),
    ],
  };
}

/** Every state reachable from a cut during step `s`, with how many subsets lead to it. */
export function possible(sc: Scenario, s: number): { outcome: Outcome; count: number }[] {
  const kinds = sc.steps[s]!.writes.map((w) => w.kind);
  const before = Math.min(s, 2);
  const after = Math.min(s + 1, 2);
  const tally = new Map<number, number>();
  for (let m = 0; m < 1 << kinds.length; m++) {
    const r = recover(kinds, m, before, after);
    tally.set(r, (tally.get(r) ?? 0) + 1);
  }
  return [...tally].sort((a, b) => a[0] - b[0]).map(([state, count]) => ({
    outcome: { state, allowed: state === before || state === after },
    count,
  }));
}
