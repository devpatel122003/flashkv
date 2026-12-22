# Durability and recovery

This page is the contract for what an acknowledgement means, the on-disk
format, and what recovery does with damaged files. Tests that check each
statement are named in brackets.

## Acknowledgement guarantees

| Mode | Started with | A reply of `OK`/value means | Survives process crash (kill -9) | Survives power loss |
|---|---|---|---|---|
| memory | no path | applied in memory | no | no |
| buffered | `--mode buffered` or a third positional arg | record handed to the kernel with `write()` | yes | **no**, and no ordering promise across segments |
| sync | default with a path | record written **and** `fdatasync()` returned, while holding the log lock; one fsync per write | yes | yes, if the disk honours flushes (not tested here) |
| group | `--mode group` | record written, then a shared `fdatasync()` covering it returned | yes | same as sync |

* `ERR storage` means **the outcome is unknown**: the record may have reached
  the file before `fdatasync` failed. After the first storage error the server
  refuses every later write (`ERR storage`) and keeps serving reads.
  [`test_persist: diskErrors`]
* In sync and group modes a write is never acknowledged before its bytes are
  covered by a successful `fdatasync`. [`test_persist: ackOrdering`, checked
  with an `Io` wrapper that records written and synced byte ranges per file]
* In group mode the writer keeps its key's shard locked until the record is
  durable, so no other client can read a value that might not survive a crash.
  Writers on *other* shards append while the fsync runs and share the next
  one. With one shard there is never more than one writer in flight, so group
  mode behaves exactly like sync mode.
* Group commit caps: `--group-wait-us N` (default 0) lets the leader wait up
  to N microseconds for more writers, and `--group-batch N` (default 0, no
  cap) wakes it early once N writers are waiting. Both defaults mean "sync as
  soon as a leader is free"; the batching comes from writers that arrive while
  the previous fsync is running.
* Version 1's serialized sync path (append + fdatasync under the log lock) is
  kept as `--mode sync`, so the two can be compared on the same build.

What the tests do and do not cover: crash tests stop the process (`kill -9`
in `tests/test_server.py`, or an exception at a named compaction step in
`tests/test_persist.cpp`). Data that reached the kernel survives these. Nothing
here simulates power loss, lost page-cache writes or a disk that lies about
flushes, so the power-loss column is a design intent, not a tested claim.

## Files

For `--path data/db` the server owns these files in `data/`:

```
db.manifest      current generation G and previous verified generation P
db.snap.G        snapshot: state at the start of segment G
db.snap.P        previous snapshot (fallback), kept until the next publish
db.log.P ...     log segments from P up to the newest, contiguous
```

All integers are little-endian.

```
segment  : "FKVLOG2\0" | u64 segment number | u32 crc32(previous 16 bytes) | records
record   : u32 len | u32 ~len | u32 crc32(body) | body[len]
body     : u64 lsn | u8 type ('S' set, 'D' delete) | i64 expiry | u32 keylen | key | value
snapshot : "FKVSNP2\0" | u64 gen | u64 cut lsn | u32 crc | 'S' records (lsn 0) | 'E' record (count)
manifest : "FKVMAN2\0" | u64 gen | u64 prev | u32 crc
```

* Every record holds the key's full resolved state (new value and absolute
  expiry, or a deletion), never an operation like "+1". Replaying a record
  twice gives the same result, which is what makes the snapshot below safe.
* LSNs (log sequence numbers) increase by exactly one across all segments.
  Recovery rejects any gap or repeat.
* Expiry is stored as an absolute time in seconds, so a key that expires while
  the server is down stays gone after restart. [`test_persist:
  expiryAcrossRestart`, `test_store: modelTest` restarts]
* Evictions (LRU/LFU policies) are logged as deletions, so recovery rebuilds
  the post-eviction state. Recovery loads every surviving record without
  evicting, so if `--maxmemory` is lowered between runs the store can start
  above the cap; new writes then evict (LRU/LFU) or fail (reject).

## Recovery policy

1. Read the manifest. A missing manifest with no generation files is a fresh
   start; a version 1 log at `<path>` is imported read-only into generation 1
   and left untouched. Generation files without a manifest are refused.
2. Load and fully validate snapshot G (header checksum, every record checksum,
   footer count) **before applying anything**. If it is damaged, use snapshot
   P and replay from segment P. If both are damaged, refuse to start.
   [`corruptSnapshotFallsBack`]
3. Replay segments in order, checking LSN continuity.
4. Damage handling:
   * **Torn tail** (allowed only at the end of the newest segment): a record
     header or body cut short by end of file, or an all-zero tail. It is
     truncated and logged; the server continues. [`tornTail`, every cut point]
   * **Anything else** (bad length/inverse, checksum mismatch in a complete
     record, LSN gap, missing segment, incomplete record before a later
     segment) refuses to start with the file, offset and LSN. This includes a
     damaged *final* record: in sync mode it may already have been
     acknowledged, so dropping it silently would break the guarantee above.
     [`interiorCorruption`]
5. Remove `*.tmp`, orphan snapshots and anything older than P.

## Compaction (SNAPSHOT and background)

`SNAPSHOT` (or the background thread when the newest segment exceeds
`--compact-bytes`, default 64 MiB, 0 disables it) runs these steps. Each named
step is a crash point covered by `compactionCrashPoints`, which also writes
between steps to show those writes survive.

1. Under the log lock: create segment G+1, fsync it and the directory, fsync
   the old segment, switch. The cut LSN is the last record of the old segment.
   (`rotated`)
2. Copy shards one at a time, each under its own lock only, and write
   `db.snap.G+1.tmp`, then fsync. Writers keep going during the copy.
   (`snapshot-written`)
3. Rename to `db.snap.G+1` (`snapshot-renamed`), fsync the directory
   (`snapshot-dir-synced`), then re-read and validate the file.
4. Write `db.manifest.tmp` {G+1, previous verified generation}, fsync
   (`manifest-written`), rename (`manifest-renamed`), fsync the directory.
5. Delete files older than the previous generation (`cleaned`).

Why a snapshot copied while writes continue is still correct: a key written
after the cut has its full new state in segment G+1, so replaying that segment
over the snapshot produces the final value whether or not the copy already
saw the write. A key not written after the cut is in the copy exactly as it
was at the cut. Peak extra memory is one shard's entries.

## Known gaps

* No power-loss or fault-injecting filesystem tests.
* Recovery reads each file fully into memory.
* LRU/LFU metadata is not persisted; after restart every key starts equal.
* No replication.
