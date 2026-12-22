# Findings

What the investigation showed, and what it means beyond this project. Method, every table and the open questions: [BENCHMARKS.md](../BENCHMARKS.md).

## The question

Sharding is the standard way to make an in-memory store scale across cores:
split the keys over N hash maps, give each its own lock, and threads working
on different keys stop waiting for each other. FlashKV's first version did
exactly that, and its own benchmark said the opposite. In a 50-client run
with 20% writes:

| Version 1, one run per cell | 1 shard | 16 shards |
|---|---|---|
| memory only | 16,670 ops/s | 14,684 ops/s |
| fsync before every reply | 7,109 ops/s (p99 40 ms) | 4,907 ops/s (p99 102 ms) |

Either the design was wrong or the measurement was. Guessing would have been
easy ("lock overhead", "cache misses"), so the goal of this version was to
find out: make the benchmark trustworthy, change one factor at a time, add
counters that show where threads wait, and keep only explanations that the
data supports. Along the way the server grew the features a real store needs
to make those measurements meaningful: durable writes with a defined
guarantee, crash recovery, compaction, eviction, and a Redis-compatible
protocol for comparison.

## Results at a glance

All numbers are medians of 5 to 7 repeated runs in alternating order on one
4-CPU Linux VM over loopback, from raw data in [bench/runs/](../bench/runs/).
Each links to its figure in the [interactive report](https://devpatel122003.github.io/flashkv/docs/bench/)
(charts, table views and a CSV of every run).

| Question | Answer |
|---|---|
| Were 16 shards really slower in memory mode? | **No.** The Python benchmark client capped out near 10.5k ops/s; a native client drove the same server at about 232k, and 1 vs 16 shards stayed within run-to-run noise. ([figure 2a](https://devpatel122003.github.io/flashkv/docs/bench/#ladder-memory)) |
| Does sharding work at all? | **Yes.** Without the network, 4 threads did 8.47M reads/s with 16 shards vs 2.12M with 1. ([figure 9](https://devpatel122003.github.io/flashkv/docs/bench/#inproc)) |
| Why was durable mode worse with 16 shards? | A lock convoy: writers held their shard lock while queueing for the single log lock and its fsync. 89% of writes found the log lock taken. ([figure 2b](https://devpatel122003.github.io/flashkv/docs/bench/#ladder-sync)) |
| What did group commit do? | Doubled durable throughput with 16 shards, **32.8k to 65.8k ops/s**, and cut p99 from 10.0 to 6.4 ms. ([figure 3](https://devpatel122003.github.io/flashkv/docs/bench/#e8-sync-vs-group-delay0)) |
| Durable writes with 16 requests pipelined per connection? | **82.4k to 497k ops/s** (50 clients) after batching each connection's writes behind one fsync and releasing locks before it, with the same guarantee to readers. ([figure 10](https://devpatel122003.github.io/flashkv/docs/bench/#pipeline)) |
| How close to Redis? | With an fsync before every reply and no pipelining, FlashKV 85.5k vs Redis 64.8k ops/s. At pipeline depth 16, Redis still leads, 514k vs 378k (pinned to 2 CPUs; Redis uses one command thread). ([figure 6](https://devpatel122003.github.io/flashkv/docs/bench/#redis)) |
| Does data survive crashes? | Every acknowledged write survived `kill -9` tests, crash points injected at each compaction step, and **7,988 simulated power-loss disks** (0 lost, 0 refused to start). |
| Recovery time? | 1,000,000 keys in about 1.03 s from the log, 0.54 s from a snapshot; about 155 bytes of memory per key. ([figure 7](https://devpatel122003.github.io/flashkv/docs/bench/#recovery)) |

## What the investigation found

**1. The benchmark was measuring itself.** Rerunning version 1's server seven
times per cell showed the 1-shard runs alone spreading from 12.9k to 17.9k
ops/s, wider than the original gap. Turning on compiler optimization changed
nothing under the Python client. Replacing the client with a small C++ load
generator (`loadgen`) raised throughput about 22 times, and the shard count
stopped mattering in memory mode. The server had been using 0.19 CPU-seconds
per run while the Python client used 1.7.

**2. Durable mode had a real problem, in the tail.** With the native client,
16 shards gave *more* throughput than 1 in sync mode (38.8k vs 31.6k) but a
*worse* p99 (8.0 vs 6.3 ms), in every repeat. Lock-wait counters, exposed
through a `STATS` command, explained it: each write took its shard lock, then
the single log lock, then waited for `fdatasync` with both held. With 16
shards, writers on different shards got past their own locks and lined up on
the log lock, still holding their shard locks, so reads on those shards lined
up behind them. Adding 1 ms to every fsync widened the gap (p99 97.7 vs
68.0 ms), and 30 gdb stack samples showed 1,284 thread-samples waiting on
shard locks with one thread inside `fdatasync` almost every time.

**3. Group commit fixed the convoy.** A writer now appends its record,
releases the log lock, and waits for an fsync that covers it; whichever
writer is free syncs everything written so far. With 16 shards durable
throughput doubled. With 1 shard it did nothing at first, which the design
predicted: each writer still held its shard lock until durable, so there was
never a second writer to batch with.

**4. Releasing that lock safely was the bigger win.** Holding the shard lock
until the fsync returned guaranteed no client could read a value a crash
might erase, but it also blocked every pipelined batch's neighbours. The
current design applies a write immediately, stores the log sequence number
(LSN) of its record in the entry, releases all locks, and replies once that
LSN is durable. A reader waits for the LSN of whatever it read (or of the
shard's newest write, if the key is missing, because a delete may not be on
disk yet). Reads of durable data wait for nothing. At pipeline depth 16 this
took durable throughput from 123k to 497k ops/s and records per fsync from
3.3 to 19.3. With 1 shard, group mode went from equal to sync mode to 3.4x
faster (122k vs 35.5k). Tests break each of the four waits on purpose and
fail every time.

**5. Results that did not go as expected, kept on record.**
- A single-threaded epoll server ran at 68k ops/s against 336k for a thread
  per connection. Stack samples put the time in `send()`: on loopback the
  sender's system call also runs the receiver's TCP processing, so one thread
  serializes all of it. Several loops with one `SO_REUSEPORT` socket each
  reached 200k (2 loops on 2 CPUs) against 215k for threads, varying from
  161k to 244k because the kernel spreads connections unevenly. A first
  attempt with one shared socket and `EPOLLEXCLUSIVE` put every connection on
  one loop. ([figure 11](https://devpatel122003.github.io/flashkv/docs/bench/#loops))
- Letting the group-commit leader wait for more writers (`--group-wait-us`)
  only hurt on this machine's fast disk; with 1 ms fsyncs, 500 µs helped by
  about 11%. ([figure 12](https://devpatel122003.github.io/flashkv/docs/bench/#groupwait))
- Sending a reply's length and body in one `send()` instead of two made no
  measurable difference.

## What this means in practice

- **A benchmark is only as fast as its client.** Check that the load
  generator is not the bottleneck (compare client and server CPU time) before
  drawing conclusions about the server.
- **Never hold one lock while waiting for a slow resource behind another.**
  The convoy came from holding a shard lock across the log lock and the
  fsync. It hurt tail latency long before it hurt throughput, so averages
  alone would have hidden it.
- **Fine-grained locks do not help if the work behind them is serialized.**
  Sharding gave 4x in process, but over TCP the network path and the single
  fsync stream were the limits.
- **Durability guarantees can be kept without holding locks**, by tracking
  which log record each reply depends on, but the bookkeeping must be tested
  by deliberately breaking it.
- **Single-sample benchmarks mislead.** Version 1's headline result was one
  run per cell, inside the noise of repeated runs.
