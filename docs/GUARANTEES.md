# What is guaranteed, and how it is tested

## After a crash

The disk model: between two flushes a device may keep any subset of the blocks in flight, may tear a
block at 512-byte sectors, and may flip bits in a block it was writing. Blocks made durable by a flush
stay as they are.

1. **The pool mounts.** No repair step is needed.
2. **The state is a prefix.** What is visible equals the state after some prefix of the operations that were
   issued, in order. Rename is atomic as a special case; no write appears without the operations before it.
3. **The prefix covers every promise.** It includes everything up to the last `fsync`, `fdatasync`, `sync`,
   snapshot or destroy that returned. `fsync` of any file makes all earlier operations durable, which is
   stronger than POSIX and is what makes rule 2 possible.
4. **Transactions are whole.** Operations inside `transact` are all in the prefix or none are.
5. **Nothing leaks.** Every allocated block is reachable and every reachable block is allocated exactly
   once. All checksums verify. Reference counts are exact.
6. **Recovery can crash too.** The same holds if power fails during replay.

`src/crash.cpp` records every block write and flush of a workload. For each interval between flushes it
builds the images a crash could leave, mounts each with the real recovery code, compares the result with
the specification and runs fsck with full verification. Intervals with up to 8 blocks in flight (10 in the
model-checking test) are enumerated completely. A crash at any earlier instant of an interval leaves a
subset of that interval's writes, so all instants are covered. Larger intervals use every prefix, every
single loss, every single survivor and random subsets. One state in 40 is crashed again during recovery.

The test also plants eight defects, one at a time, and must find each: no flush before the uberblock, no
flush after a log record, checksums ignored, freed blocks reused at once, log records reordered, a
transaction split over records, the uberblock overwritten in place, and the log never replayed.

## Against silent corruption

A read returns the bytes that were written or an error. Damage within the redundancy of an extent is
repaired by the read that finds it. `fsck` and `scrub` check every copy and every parity column.
Tests destroy every block of each device in turn, corrupt each block of an image in turn (noise, bit
flips, zeros, misplaced copies of valid blocks), and require identical content or a refusal.

## Concurrency

Operations on one volume from several threads are linearizable for metadata: each takes effect at one
instant between call and return. Writers take a volume-wide lock. Readers take it shared only to look up
block pointers, then do I/O, verification and decompression without any lock; an epoch pin keeps those
blocks from being reused. Tests record histories from four threads and search for a legal order, and race
readers with commits, snapshots, scrubs and rolled-back transactions. Tests use at most four threads.

A read that spans several records of a file sees one consistent version, because pointers are copied
under the lock. The offset of a descriptor shared between threads is not updated atomically with a read.

## Directory iteration

Entries come in order of creation, identified by a cookie that never changes. An entry that exists for the
whole listing is returned exactly once, whatever is added or removed meanwhile. A renamed entry gets a new
cookie and may be seen under both names.

## Failure handling

If a commit fails part way (a device error, for instance), or an operation hits an unreadable block, the
volume refuses further changes until it is reopened. Reopening returns to the last commit plus the log.

A clone, destroy, receive, defragmentation or device removal that fails part way (an unreadable node, no
contiguous run) is undone by reloading the state committed just before it.

An image file is locked while it is open: one writer, or several readers. `salvage` says when metadata was
unreadable, because missing records then look like holes.

## Not guaranteed

- The encryption is for study. It has been checked against RFC 8439 vectors only, is not constant time in
  every respect, leaks sizes and structure, does not authenticate uberblocks and cannot stop rollback.
- Opening only a stale half of a mirror mounts its old state. Keep images together.
- An uberblock whose tree is destroyed beyond redundancy is not bypassed automatically; use `salvage`.
- `mtime` and `ctime` follow the host clock and are outside the specification's comparison.
