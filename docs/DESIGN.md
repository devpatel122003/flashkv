# Design requirements and decisions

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

## Decision: group commit keeps the shard locked until the record is durable

The most consequential choice was how to make durable writes cheaper without
weakening what a reply means.

Version 1 held the log lock across `write()` and `fdatasync()`, so every
durable write paid one fsync in series. With 16 shards that also created a
convoy: writers on different shards each grabbed their shard lock, then
queued for the single log lock, and every read on those shards waited behind
the queue. That is the mechanism behind the worse tail latency with 16 shards
in sync mode ([BENCHMARKS.md](../BENCHMARKS.md)).

Group mode releases the log lock right after `write()`, so writers on other
shards can append while one fsync runs, and the next fsync covers all of them.
The writer keeps **its own shard** locked until the fsync that covers its
record returns, and only then applies the change in memory and replies.
Consequences:

* No client can ever read a value that might be lost in a crash.
* Ordering per key is the log order, because the shard lock is held from read
  to apply.
* Batching only happens across shards. With one shard there is never a second
  writer to batch with, so group mode equals sync mode there. This is a
  property of the design, and the measurements show it.

**Rejected alternative: apply first, hold replies until durable.** Apply the
write in memory and release every lock immediately, then hold the writer's
reply until the covering fsync returns. This batches even with a single shard.
To keep the guarantee, every *reader* that saw the new value would also have
to wait for that fsync before replying, which means tracking the newest
unsynced log position each read observed. A single-threaded server gets that
for free by sending all replies after the loop's fsync (Redis with
`appendfsync always` works roughly this way). With a thread per connection it
is extra bookkeeping on every read, and getting it wrong silently breaks the
durability promise. Without that bookkeeping, a client could read a value and
act on it, and then the value could be gone after a crash. Holding the shard
lock instead keeps the rule simple enough to test directly (`ackOrdering`).
On this machine group commit with 16 shards gave about 2x the throughput of
sync mode, so most of the benefit comes back once there are several shards.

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
  with 16-deep pipelining. See BENCHMARKS.md.
* **Strict tail policy.** Only an incomplete record or zero-filled tail at the
  end of the newest segment is truncated. A complete record with a bad
  checksum stops recovery even at the end, because in sync mode it may already
  have been acknowledged.
