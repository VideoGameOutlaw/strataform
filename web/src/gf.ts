// CRC32C and Reed-Solomon over GF(2^8): the same polynomial and coefficients as src/rs.cpp.
const crcTable = new Uint32Array(256).map((_, i) => {
  let c = i;
  for (let k = 0; k < 8; k++) c = c & 1 ? (c >>> 1) ^ 0x82f63b78 : c >>> 1;
  return c >>> 0;
});

export function crc32c(data: Uint8Array): number {
  let c = 0xffffffff;
  for (const b of data) c = (c >>> 8) ^ crcTable[(c ^ b) & 255]!;
  return ~c >>> 0;
}

const exp = new Uint8Array(512);
const log = new Uint8Array(256);
for (let i = 0, x = 1; i < 255; i++) {
  exp[i] = exp[i + 255] = x;
  log[x] = i;
  x <<= 1;
  if (x & 256) x ^= 0x11d;
}

export const mul = (a: number, b: number): number => (a && b ? exp[log[a]! + log[b]!]! : 0);
export const inv = (a: number): number => exp[255 - log[a]!]!;
/** Coefficient of data column i in parity j: (2^j)^i. */
export const coef = (j: number, i: number): number => exp[(j * i) % 255]!;

export function encode(data: Uint8Array[], p: number): Uint8Array[] {
  const n = data[0]!.length;
  return Array.from({ length: p }, (_, j) => {
    const out = new Uint8Array(n);
    data.forEach((col, i) => col.forEach((v, x) => (out[x] = out[x]! ^ mul(v, coef(j, i)))));
    return out;
  });
}

/** Rebuilds missing columns in place; false when more are missing than there are parities. */
export function reconstruct(cols: Uint8Array[], have: boolean[], k: number): boolean {
  const rows: number[] = [];
  for (let c = 0; c < cols.length && rows.length < k; c++) if (have[c]) rows.push(c);
  if (rows.length < k) return false;
  const m = rows.map((c, r) => {
    const row = new Array<number>(2 * k).fill(0);
    for (let i = 0; i < k; i++) row[i] = c < k ? (c === i ? 1 : 0) : coef(c - k, i);
    row[k + r] = 1;
    return row;
  });
  for (let i = 0; i < k; i++) {
    const piv = m.findIndex((row, r) => r >= i && row[i] !== 0);
    if (piv < 0) return false;
    [m[i], m[piv]] = [m[piv]!, m[i]!];
    const f = inv(m[i]![i]!);
    m[i] = m[i]!.map((v) => mul(v, f));
    for (let r = 0; r < k; r++) {
      const g = m[r]![i]!;
      if (r !== i && g) m[r] = m[r]!.map((v, x) => v ^ mul(g, m[i]![x]!));
    }
  }
  const n = cols[rows[0]!]!.length;
  const data = Array.from({ length: k }, (_, i) => {
    const out = new Uint8Array(n);
    rows.forEach((c, r) => cols[c]!.forEach((v, x) => (out[x] = out[x]! ^ mul(v, m[i]![k + r]!))));
    return out;
  });
  const all: Uint8Array[] = [...data, ...encode(data, cols.length - k)];
  all.forEach((c, i) => {
    if (!have[i]) cols[i] = c;
  });
  return true;
}
