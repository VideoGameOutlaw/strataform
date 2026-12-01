// A small parity pool with real bytes: variable-width stripes over several devices.
import { crc32c, encode, reconstruct } from "./gf.ts";

export interface Column {
  dev: number;
  row: number;
  crc: number;
}
export interface Stripe {
  k: number;
  cols: Column[];
}
export type Read = "verified" | "healed" | "lost";

export class StripePool {
  media: (Uint8Array | null)[][]; // media[device][row]
  stripes: Stripe[] = [];
  readonly devices: number;
  readonly rows: number;
  readonly parity: number;
  constructor(devices: number, rows: number, parity: number) {
    this.devices = devices;
    this.rows = rows;
    this.parity = parity;
    this.media = Array.from({ length: devices }, () => new Array<Uint8Array | null>(rows).fill(null));
  }
  /** Stores data in as many columns as it needs, each on its own device. */
  write(data: Uint8Array[]): boolean {
    const k = data.length;
    const order = Array.from({ length: this.devices }, (_, d) => d)
      .map((d) => ({ d, row: this.media[d]!.indexOf(null) }))
      .filter((x) => x.row >= 0)
      .sort((a, b) => a.row - b.row || a.d - b.d);
    if (order.length < k + this.parity) return false;
    const cols = [...data, ...encode(data, this.parity)];
    this.stripes.push({
      k,
      cols: cols.map((c, i) => {
        const { d, row } = order[i]!;
        this.media[d]![row] = c.slice();
        return { dev: d, row, crc: crc32c(c) };
      }),
    });
    return true;
  }
  private bytes(c: Column): Uint8Array {
    return this.media[c.dev]![c.row]!;
  }
  good(c: Column): boolean {
    return crc32c(this.bytes(c)) === c.crc;
  }
  stripeAt(dev: number, row: number): number {
    return this.stripes.findIndex((s) => s.cols.some((c) => c.dev === dev && c.row === row));
  }
  corrupt(dev: number, row: number, seed: number): boolean {
    const b = this.media[dev]![row];
    if (!b) return false;
    b[seed % b.length] = b[seed % b.length]! ^ (1 + (seed % 255));
    return true;
  }
  read(i: number): Read {
    const s = this.stripes[i]!;
    const have = s.cols.map((c) => this.good(c));
    if (have.every(Boolean)) return "verified";
    const cols = s.cols.map((c) => this.bytes(c).slice());
    if (!reconstruct(cols, have, s.k)) return "lost";
    s.cols.forEach((c, x) => (this.media[c.dev]![c.row] = cols[x]!));
    return s.cols.every((c) => this.good(c)) ? "healed" : "lost";
  }
}
