# On-disk format, version 1

All integers are little endian unless a key says otherwise. A block is 4096 bytes. `var` is a
LEB128-style variable-length integer, `blob` is a `var` length followed by bytes.

## Device layout

| Blocks | Content |
|---|---|
| 0 | Label: magic, pool id, device id, padding, BLAKE2b-256 of the rest of the block |
| 1 to 8 | Uberblock ring A |
| 9 to 16 | Uberblock ring B |
| 17 to 17 + L - 1 | Intent log, half 0 |
| 17 + L to 17 + 2L - 1 | Intent log, half 1 |
| the rest | Extents, in allocation groups of 1024 blocks |

`L` is chosen at creation (default 64).

## Uberblock

Transaction group `n` writes one block to slot `n mod 8` of both rings on every device:

```
magic u64, version u32, pool id u64, txg u64, epoch nonce u64
parity u8, widest stripe u8, record size u32, flags u8 (1 lz, 2 dedup, 4 duplicate metadata)
log blocks per half u32, node capacity u32, KDF iterations u32
salt blob, key check blob
device count u8, then per slot: device id u64, state u8, blocks u32
block pointer: pool tree; block pointer: space tree; block pointer: reference tree
zero padding, BLAKE2b-256 of the rest of the block
```

Mounting takes the valid uberblock with the highest txg on any device. The epoch nonce changes with
every commit and is the only thing that makes a log record valid.

## Block pointer

```
kind u8 (0 none, 1 node, 2 data, 3 accounting node)
flags u8 (1 LZ, 2 encrypted, 4 deduplicated)
k << 4 | p u8
logical length var, stored length var, blocks per column var, birth txg var
BLAKE2b-256 of the stored bytes
nonce (12 bytes) and tag (16 bytes) when encrypted
k + p columns: device u8, first block u32, CRC32C of the column u32
```

An extent has `k` data columns and `p` parity columns, each a run of equal length on its own device.
The stored bytes are cut into data columns in order and padded with zeros. Parity column `j` is the sum
over `i` of `(2^j)^i * data[i]` in GF(2^8) modulo `x^8 + x^4 + x^3 + x^2 + 1`. With `k = 1` every parity
is a copy, so mirrors are the same format. `k` is the smallest of: stored blocks, members minus `p`, the
pool's widest stripe, and 8. It shrinks further when space is tight. Metadata always uses `k = 1`; on a
pool without parity it is stored twice unless `meta_dup` was turned off, on two devices if there are two.

The hash lives in the parent, so the whole pool is a Merkle tree rooted in the uberblock. The column CRC
says which column is bad; the hash decides whether the result is right.

## B+tree node

```
magic "SNOD" u32, CRC32C of the body u32, body length u32
body: leaf u8, tree kind u8, birth u64, entry count var, entries (key blob, value blob)
```

Internal values are encoded block pointers; an internal key is a lower bound for its child, and the
first bound of a node is never above any key below it. Nodes hold at most `node capacity` bytes, counting
an internal entry as its key plus 148 bytes, and an underfull node (below a quarter) is merged when it and
a neighbour fit in three quarters of a node. Nodes are never compressed, so salvage can find them by scan.

## Trees

**Pool tree** (kind 2): `"D" + id` is a dataset (name, flags, guid, origin, created, next inode, quotas,
usage, root pointer); `"H" + hash` is a deduplication entry; `"N"` is the next dataset id.

**Filesystem tree** (kind 1), one per dataset. Keys start with a big-endian inode number and a type byte:

| Type | Rest of key | Value |
|---|---|---|
| 0x10 | | mode, links, size, parent, next cookie, mtime, ctime (`var` each) |
| 0x20 | CRC32C of name (4, big endian), name | inode, cookie, type |
| 0x28 | cookie (8, big endian) | inode, type, name |
| 0x30 | attribute name | attribute value |
| 0x40 | record index (8, big endian) | extent |
| 0x70 | inode (8), under inode 0 | open but unlinked |

An extent value is `0` followed by up to 768 bytes of content, or `1`, a count and that many block
pointers. The content of a record ends at its last non-zero byte; an all-zero record has no entry.
Several pointers are used when no contiguous run was available. A list too long for one entry has type `2`
instead of `1` and continues under the same key followed by a byte 1, then 2, and so on; the last part has
type `1`.

**Space tree** (kind 3): `device u8, group u32` (big endian) maps to the group's allocation bitmap, as 128
raw bytes or as alternating run lengths, whichever is shorter. Groups with nothing allocated are absent.

**Reference tree** (kind 4): `device u8, block u32` of an extent's first column maps to its reference count,
only when that is two or more.

The space and reference trees do not account for their own blocks. Mounting walks them and marks what
they occupy. That removes the circularity of an allocator whose metadata has to be allocated.

## Intent log

Each group uses half `txg mod 2` from its start. A record begins on a block boundary:

```
magic u32, epoch nonce u64, sequence u32, length u32, encrypted u8
nonce (12) and tag (16) when encrypted
BLAKE2b-256 of everything above and the payload
payload: blobs, each one atomic group of operations
```

Replay reads records with the current nonce and sequence 0, 1, 2, ... and stops at the first that fails.
A record is written to max(2, parity + 1) devices where available and read from whichever copy is intact.

## Strata-LZ

Repeated: literal count `var`, literals, match length minus 4 `var`, distance `var`. The stream ends when the
known output length is reached, which may be after literals. Compression is kept only if it saves a block.

## Encryption

ChaCha20-Poly1305 over the stored bytes of every extent, node and log record; key from
PBKDF2-HMAC-SHA256; nonce = 64-bit random per mount, mixed with the epoch nonce, then a 32-bit counter.
Associated data binds kind, flags, length and birth. Labels and uberblocks are not encrypted. Deduplication
and encryption cannot be combined.

## Send stream

`STRATASEND1`, base guid (0 for full), target guid, snapshot name, record size, next inode, usage, then items
in key order: `1` put (key, value), `3` put data (key, record plaintext), `2` delete (key), `0` end; then
BLAKE2b-256 of all of it. Streams are plaintext and carry no signature: the hash detects damage, not forgery.
