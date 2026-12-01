# Strataform

Strataform is a copy-on-write, checksummed, snapshotting file system in dependency-free C++20 that lives in
ordinary image files and ships with the crash simulator that tests it.

**[Open the live demo](https://videogameoutlaw.github.io/strataform/)**: watch blocks being copied up to the
root, crack blocks and heal them from parity, pull the plug at any instant, defragment shared files.

![Two roots over shared leaves; the dashed path is a pending change](docs/strataform.svg)

> Built by Claude Opus 5.5, published as an experiment.

There is no kernel driver and nothing is mounted. It is a library and a command-line tool for images.
Do not keep data in it that you cannot lose.

## What is here

- **On disk.** A ring of uberblocks, a Merkle tree of blocks checked by CRC32C per column and BLAKE2b-256 per
  extent, copy-on-write B+trees for files, directories, attributes, free space and reference counts,
  allocation groups with run-length space maps, records up to 1 MiB with small files and tails packed into
  leaves, delayed allocation, transaction groups, and an intent log for `fsync`.
- **Files.** Open, read, write, append, truncate, rename with exact replacement rules plus no-replace and
  exchange, hard links, symlinks, extended attributes, sparse files, hole punching, seek to data or hole,
  reflinks, open-but-unlinked files, quotas on bytes and inodes, an mmap-like page view, and atomic
  transactions over any number of files.
- **Datasets.** Snapshots, writable clones, full and incremental send and receive.
- **Storage.** LZ compression, block deduplication, ChaCha20-Poly1305 encryption (for study, unaudited),
  striping, mirrors, and one to three Reed-Solomon parities with a stripe width that follows the extent,
  self-healing reads, scrub, resilver, hot spares, device removal, online growth, defragmentation that keeps
  sharing intact, trim, an offline verifier, and a salvage tool that works without any uberblock.
- **Performance machinery.** An adaptive replacement cache, background prefetch, write throttling, and a disk
  wrapper with simulated seeks for measuring them.

## Build and run

A C++20 compiler is enough. Either of these works:

```sh
scripts/build.sh release            # plain clang++ (or CXX=...), output in build/release
cmake -S . -B build && cmake --build build
```

```sh
S=build/release/strataform
$S mkfs a.img,b.img,c.img --size 64M --parity 1
$S cp-in a.img,b.img,c.img src /src
$S snapshot a.img,b.img,c.img main@one
$S corrupt b.img 100 4000           # overwrite 4000 blocks of one image with noise
$S scrub a.img,b.img,c.img          # ... and watch them being rebuilt
$S fsck a.img,b.img,c.img
$S cp-out a.img,b.img,c.img main@one:/src copy
$S crash-test --seeds 20            # simulate power failures
$S crash-test --seeds 50 --bug reuse-freed
```

Run it without arguments for every command. The library entry point is `Volume` in
[src/volume.hpp](src/volume.hpp).

## How it works

**A change never touches what is in use.** Trees are edited in memory as private copies of the path from a
leaf to the root. A commit writes file data first, then the changed nodes from the leaves up, each to free
space, so every pointer carries the hash of finished bytes. Then it waits for the devices, writes an
uberblock holding the new roots into the next slot of two rings, and waits again. Until that slot is
durable the old root is complete, because blocks freed by a group are only reused after it commits.

**Sharing is reference counts with lazy propagation.** A snapshot adds one reference to a root. When a tree
copies a node that has more than one reference, the copy's children each gain a reference and the original
loses one. Clones, reflinks and deduplication use the same counts. Only counts of two or more are stored.

**The allocator does not describe itself.** Recording free space in a copy-on-write tree normally needs space
for the record of the record. Here the space and reference trees leave out their own blocks; mounting
walks those two trees, which it has to read anyway, and marks what they occupy.

**fsync goes to a log.** Operations are kept as small replayable records. `fsync` appends everything issued
since the last commit to the log as one checksummed record, so what a crash leaves is always a prefix of
history that includes everything promised. Recovery re-executes the log through the same code as live
calls. A transaction is one group in one record; undoing one returns to the last commit and re-executes
what came before it.

**One redundancy scheme.** An extent is `k` data columns and `p` parity columns on distinct devices, with
coefficients `(2^j)^i`. With one data column the parities are copies, so a mirror is the narrowest stripe.
Each column has a checksum, so the bad ones are known and only need solving for.

**Removal and defragmentation** rewrite the affected extents once, remember where each went, and redirect
every pointer in every snapshot in one commit, so sharing survives.

The byte-level format is in [docs/FORMAT.md](docs/FORMAT.md). What is promised, and how each promise is
tested, is in [docs/GUARANTEES.md](docs/GUARANTEES.md).

## Tests

```sh
build/release/tests                 # everything; pass a name to select
python3 spec/model.py build/release/strataform --ops 1000000
scripts/cli-test.sh build/release/strataform
STRATA_SCALE=0.2 build/asan/tests   # after scripts/build.sh asan tests
cd web && npm install && npm test
```

- Two specifications of the visible file system, one in C++ and one in Python, run in lockstep with it on
  random commands, including crashes after `fsync`. Disagreements are minimised.
- Crash oracle: every write of a workload is recorded, and the images a power cut could leave are mounted,
  compared with the specification and verified. Small intervals and 512 small workloads are exhaustive.
  Eight planted bugs must all be found.
- Published vectors for CRC32C, BLAKE2b, SHA-256, HMAC, PBKDF2 and ChaCha20-Poly1305; every erasure pattern
  of every stripe shape; the B+tree against `std::map`.
- Shattered free space, failures part way through maintenance, images opened twice, refused commands.
- Corruption of every block in turn, whole-device loss, hostile streams, exact space accounting, send and
  receive equality, snapshot immutability, a linearizability checker with its own negative tests, and
  thread tests under ThreadSanitizer.
- The browser model is tested against recorded runs of the C++ code: tree shapes, write and reference
  counts, parity bytes, and the outcome of every crash subset.

Results measured on one machine (x86-64 macOS, Apple clang 17, busy with other work). The lockstep rows used
`STRATA_SCALE=4` and `--ops 1000000` plus `--ops 300000 --record 32768`; the rest are the defaults. The whole
suite also ran under AddressSanitizer with UndefinedBehaviorSanitizer at `STRATA_SCALE=0.15`, and the thread
tests under ThreadSanitizer:

| Check | Size | Outcome |
|---|---|---|
| Lockstep with the C++ specification, seven pool layouts | 1,292,819 commands | no differences |
| Lockstep with the Python specification | 1,302,063 commands | no differences |
| Crash states, 512 three-command workloads, all subsets | 89,676 states | all allowed |
| Crash states, random workloads in the default test run | 16,391 states | all allowed |
| Crash states, `crash-test` with 400 seeds on one device and 100 on single parity | 241,207 states | all allowed |
| Crash states during defragmentation, trim and device removal | 10,045 states | all allowed |
| Planted bugs | 8 | all found, minimised to 2 to 7 commands |
| Erasure patterns | 2,340 | all as predicted |
| Blocks destroyed one device at a time | 1,735 | all healed |
| Corrupted images without data redundancy | 1,400 | 1,064 identical, 336 refused, none wrong |
| Corrupted images with redundancy | 1,400 | all identical |
| Linearizability histories, four threads | 250 (6,000 operations) | all linearizable |

## Benchmarks

`build/release/bench`, one run on the same busy machine, one thread. These are modest numbers: every
block is hashed twice with portable code and written through a heap-allocated memory device.

| Measurement | Result |
|---|---|
| CRC32C / BLAKE2b / ChaCha20-Poly1305 | 1717 / 431 / 269 MB/s |
| LZ compress / decompress, word soup, ratio 3.16 | 53 / 137 MB/s |
| Parity 1 / parity 3 encode, four data columns | 670 / 216 MB/s |
| 128 MB file, one device, uncompressed | write 120, read 243 MB/s |
| same, compressible text | write 34, read 111 MB/s |
| same, encrypted | write 48, read 65 MB/s |
| same, two-way mirror | write 53, read 226 MB/s |
| same, double parity on six devices | write 107, read 287 MB/s |
| same, deduplication on, unique data | write 56, read 226 MB/s |
| same, image file instead of memory | write 44, read 209 MB/s |
| Create one million files in one directory | 41,558 per second |
| Random lookups in it, cache smaller than the tree | 23,390 per second |
| List it in order | 2.6 million entries per second |
| Snapshot it | 0.22 ms |
| Incremental send after one unlink in it | 49 ms, 164 bytes |
| 4 KiB write and fsync on a simulated disk (8 ms seek), through the log | 2.1 ms |
| same, with a full commit each time | 36.3 ms |

## Limitations

- It is not a mountable file system, and there is no FUSE layer.
- All changes take one volume-wide lock. Only reads run in parallel, and not their lookups with a writer.
- A commit happens inside the call that triggers it, so some calls are slow.
- `fsync` makes everything earlier durable, not just one file. Workloads with much unsynced data pay for it.
- Records are fixed size per pool. Small random overwrites rewrite whole records.
- Attribute values are limited to 1024 bytes and an attribute or symlink must fit in a tree node.
- Holes are tracked per record. Quotas count logical file sizes, so holes count.
- Space admission is conservative: a parity pool reports full earlier than its arithmetic limit.
- Send and receive hold the stream in memory, and receive applies it in one transaction group. Streams are
  plaintext and unsigned.
- Scrub, fsck, resilver, defragmentation and device removal stop writers while they run.
- Reference counts of shared blocks are held in memory. Deduplication does not combine with compression
  or encryption.
- A parity pool cannot change its parity level, and devices cannot shrink.
- The crash model treats a completed flush as truth. A device that lies about flushes defeats it.
- The page has been checked against a stub DOM and by rendering its canvases offline; the Playwright
  checks in `web/tests/page.mjs` are written for CI and were not run on the development machine.

## License

MIT
