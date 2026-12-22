# Design requirements and decisions

## Architecture

```mermaid
flowchart LR
  C[Clients] -->|"4-byte length + tokens,<br/>or RESP"| S["server.cpp<br/>thread per connection<br/>(--event-loop: epoll loops)"]
  S --> P["protocol.cpp<br/>FrameDecoder / RespDecoder,<br/>parseCommand"]
  P --> R["Store::run / runBatch<br/>lock shards once each,<br/>ascending order"]
  R -->|reads| M[("N shards<br/>unordered_map")]
  R -->|writes| L["log lock<br/>capacity check, append"]
  L --> W["Log (persist.cpp)<br/>sync: fdatasync under lock<br/>group: shared fdatasync,<br/>replies wait for their LSN"]
  W --> F[("db.log.N segments<br/>db.snap.N, db.manifest")]
  T["maintenance thread<br/>expiry sweep, compaction"] --> M
  T --> W
```

- **Network.** By default a thread per connection. Requests that arrive
  together (pipelined) are parsed and run as one batch and answered with one
  `send()`. The first byte tells a RESP client from a native one.
- **Store.** Keys hash to shards, each an `unordered_map` behind a mutex. A
  command locks the shards it touches once each, in ascending order, so
  multi-key commands cannot deadlock and `MGET` sees one instant.
- **Log.** Every write appends a record holding the key's full new state, an
  absolute expiry, a CRC32 and a sequence number. Segments rotate; a manifest
  names the current and previous snapshot.
- **Compaction.** Rotate to a new segment, then copy shards one at a time
  while writes continue. Because records hold full state, replaying the new
  segment over the copy gives the right result either way.
- **Recovery.** Validate the snapshot completely (fall back to the previous
  one if damaged), replay segments checking for sequence gaps, truncate only
  a torn tail, refuse anything else.
- **Memory limit.** `--maxmemory` with `reject`, approximate `lru` or `lfu`
  eviction. Evictions are logged, so they survive restarts.

File format and recovery rules: [DURABILITY.md](DURABILITY.md).
Start reading the code at [store.cpp](../store.cpp) (`Store::attempt`) and
[persist.cpp](../persist.cpp) (`Log::recover`, `Log::waitDurable`).

## Repository layout

| Path | Contents |
|---|---|
| `server.cpp`, `protocol.*`, `store.*`, `persist.*` | the server, wire protocols, sharded store, log and recovery |
| `loadgen.cpp`, `client.py` | native load generator and a small Python client |
| `tests/` | C++ unit, model, crash and power-loss tests; Python integration tests |
| `fuzz/` | libFuzzer targets and corpora |
| `bench/` | benchmark runner, report generator, profiles and every raw run |
| `docs/` | design, durability, the generated report and the demo |

## What FlashKV is for

A small key/value server for one machine, built to answer two questions with
measurements: which workloads gain from splitting the keyspace into shards,
and how a durable log changes write latency. It is a teaching and
measurement project, not a production database.

## Requirements

**Commands.** `SET key value` (clears any TTL), `GET`, `DEL`, `EXPIRE key
seconds`, `TTL`, `INCR`, `MGET key...`, plus `SNAPSHOT` and `STATS`.

* Missing keys: `GET`/`MGET` reply `(nil)` (so that string is reserved as a
  value), `DEL`/`EXPIRE` reply `0`, `TTL` replies `-2`.
* `INCR` treats a missing key as 0, keeps an existing TTL, replies `ERR type`
  for a non-integer value and `ERR overflow` at `9223372036854775807`; the
  stored value is unchanged on error.
* `EXPIRE` validates its argument before looking up the key (`ERR ttl` for
  negative, non-numeric or overflowing values). `EXPIRE key 0` deletes.
* Expired keys are removed lazily on access and by a bounded background sweep
  (64 buckets per shard every 250 ms).
* Errors are replies (`ERR syntax`, `ERR frame`, `ERR output`, `ERR capacity`,
  `ERR storage`, `ERR memory`, `ERR snapshot`); they never close the connection.

**Protocol.** Each request and reply is a 4-byte big-endian length followed by
1 to 65,536 bytes. A request is whitespace-separated tokens, so keys and values
cannot contain whitespace. A bad length closes the connection. Replies on one
connection come back in request order. Unchanged from version 1.

**Limits.** At most `--max-conns` (64) connections; extra connections are
closed. Connections idle for `--idle-ms` (2,000 ms) are closed, and so is a
client that stops reading replies for that long. The thread-per-connection
server keeps one reply in flight per connection; the event-loop prototype
stops reading from a client with more than 1 MiB of unsent replies.

**Concurrency.** Keys map to shards by hash. An operation locks the shards it
touches once each, in ascending order, so two `MGET`s naming the same keys in
opposite orders cannot deadlock, and an `MGET` sees one consistent instant
across its keys. Duplicate keys are answered in request order.

**Memory.** `--maxmemory` (64 MiB) counts key and value bytes, not overhead.
`--evict reject` (default) fails a write that would exceed it with `ERR
capacity`; deletes and shrinking writes still succeed. `--evict lru|lfu`
samples 5 random entries and evicts the least recently / least frequently
used, taking every shard lock on that slow path.

**Durability.** See [DURABILITY.md](DURABILITY.md) for modes, file format,
recovery and compaction.

**Out of scope.** Replication and failover, authentication, binary-safe
values, multi-key transactions.

## Decision: group commit, and what a reader may see

The most consequential choice was how to make durable writes cheaper without
weakening what a reply means: no client may read a value, or a missing key,
that a crash could undo.

Version 1 held the log lock across `write()` and `fdatasync()`, so every
durable write paid one fsync in series. With 16 shards that also created a
convoy: writers on different shards each grabbed their shard lock, then
queued for the single log lock, and every read on those shards waited behind
the queue. That is the mechanism behind the worse tail latency with 16 shards
in sync mode ([BENCHMARKS.md](../BENCHMARKS.md)).

**First version: keep the shard locked until durable.** Group mode released
the log lock right after `write()`, so writers on other shards could append
while one fsync ran and share the next one. Each writer kept its own shard
locked until the covering fsync returned. That kept the read rule trivially
true, and it doubled throughput with 16 shards, but batching only happened
across shards: with one shard there was never a second writer to batch with.
When pipelined requests were batched per connection (one fsync wait for a
whole batch), the batch held its shards across the fsync, and profiles showed
most time spent waiting for shard locks.

**Current version: apply first, wait on log positions.** This was rejected
at first as too easy to get wrong; the measurements made it worth doing
carefully.

* A write appends its record, applies the change in memory, and stores the
  record's log sequence number (LSN) in the entry and as the shard's newest
  LSN. It releases its locks, then waits until that LSN is durable before
  replying.
* A read notes the LSN of every entry it returns, or the shard's newest LSN
  for a key that is missing (it may be missing because of a delete that is not
  yet durable), releases its locks, and waits for the largest of those before
  replying. Reads of durable data wait for nothing.
* A snapshot waits for the newest LSN it copied before publishing, so it never
  makes undurable data the recovery source.
* If the fsync fails, every request waiting on it gets `ERR storage`, reads
  included, because the value they saw may not survive.

Ordering per key is still the log order, because the shard lock is held from
read to append. The tests that guard the rule are mutation-checked: in
`tests/test_persist.cpp` (`pipelineBatch`), skipping the reader's entry wait,
the reader's missing-key wait, the snapshot's wait, or the writer's wait each
makes a test fail. The cost is 8 bytes per entry, which packing the LRU clock
into 32 bits paid for.

Result at pipeline depth 16, 50 clients: 123k ops/s with locks held across the
fsync, 497k after; with one shard, group mode went from equal to sync mode to
3.4x faster ([BENCHMARKS.md](../BENCHMARKS.md), items 5 and 13).

## Other choices, briefly

* **Fuzzy snapshot instead of stop-the-world.** Version 1 held every shard lock
  while writing the snapshot. Compaction now copies one shard at a time and
  relies on records holding full resolved state (see DURABILITY.md). Rejected:
  `fork()` copy-on-write like Redis; it is fragile in a multithreaded process
  and hard to run under the sanitizers.
* **Thread per connection stays the default.** The epoll prototype was about
  5x slower for clients that send one request at a time on this machine,
  because on loopback each `send()` runs the receiver's TCP processing in the
  sender's thread, and one thread serializes all of it. It was faster only
  with 16-deep pipelining. `--loops N` now runs several loops, each with its
  own `SO_REUSEPORT` socket; on two CPUs two loops roughly matched the
  thread server but varied run to run. See BENCHMARKS.md.
* **Strict tail policy.** Only an incomplete record or zero-filled tail at the
  end of the newest segment is truncated. A complete record with a bad
  checksum stops recovery even at the end, because in sync mode it may already
  have been acknowledged.
