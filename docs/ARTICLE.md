# Why sixteen shards looked slower on my workload

*Draft engineering write-up. Every number links back to a run in
[bench/runs/](../bench/runs/); the charts are in the
[benchmark explorer](bench/index.html).*

## The observation

FlashKV splits its keys across shards, each with its own lock, so more
shards should mean less waiting. Version 1's benchmark said the opposite. In
a 50-client run with 20% writes:

| | 1 shard | 16 shards |
|---|---|---|
| memory only | 16,670 ops/s | 14,684 ops/s |
| fsync per write | 7,109 ops/s (p99 40 ms) | 4,907 ops/s (p99 102 ms) |

That was one pass per cell, on another machine, with a Python client and,
as it turned out, an unoptimized build. Before explaining it, I tried to
reproduce it.

## Changing one thing at a time

I reran the version 1 server 7 times per cell in alternating order, then
changed one factor per step ([figure 2](bench/index.html#ladder-memory)).

1. **Same Python client, this machine.** 10.5k vs 10.9k ops/s in memory mode,
   with overlapping ranges. On 2 CPUs, closer to the original host: 14.3k vs
   15.7k, but the 1-shard runs alone spread from 12.9k to 17.9k. The original
   16,670 vs 14,684 fits inside that spread.
2. **Turn on optimization.** CMake had no default build type, so version 1
   was benchmarked at `-O0`. `-O2` changed nothing under the Python client.
3. **Replace the client.** A small C++ load generator with the same workload
   drove the same `-O0` server at about 232,000 ops/s, roughly 22 times the
   Python client's ceiling. With the Python client the server had used about
   0.19 CPU-seconds per run against the client's 1.7.

So in memory mode the benchmark had been measuring its own client, and the
shard count was noise. Memory mode stays flat with the native client too
(273k vs 273k at `-O2`).

The sync-mode cells did not flatten. With the native client, 16 shards had
**more** throughput (38.8k vs 31.6k) but a **worse** p99 (8.0 vs 6.3 ms), and
that held in every repeat.

## What the counters showed

I added lock-wait counters to the server (a `try_lock` first, and only a
contended acquire is timed) and exposed them through a `STATS` command. For
the current server in sync mode, 50 clients:

| | 1 shard | 16 shards |
|---|---|---|
| writes that found the log lock held | 0% | 89% |
| records per fsync | 1.00 | 1.00 |

Every write took its shard lock, then the single log lock, then waited for
`fdatasync` with both held. With 16 shards, writers on different shards got
past their shard locks and queued on the log lock, each still holding its
shard lock, so reads on those shards queued behind them. With one shard
there is no second lock to queue on: a write blocks everyone, but only for
its own fsync.

To check this was the mechanism and not this disk, I added an experiment
flag that sleeps 1 ms after each real `fdatasync`. Throughput dropped to
about 3,100 ops/s for both shard counts (every write still pays its own
fsync) and the gap in the tail widened: p99 97.7 ms with 16 shards against
68.0 ms with one, in all five repeats.

Stack samples told the same story without the counters. With the 1 ms
sleep and 16 shards, I paused the server 30 times with gdb and recorded what
every request thread was doing: 1,284 thread-samples were waiting for a
shard lock, 196 for the log lock, and in 28 of the 30 samples one thread was
inside `fdatasync`. One thread doing I/O, everyone else in line behind it.

## One change

If writers on different shards are already queued, they could share one
fsync. Group commit does that: a writer appends its record, **releases the
log lock**, and waits for an fsync that covers it; whoever is free becomes
the leader and syncs everything written so far. The writer keeps its own
shard locked until then, so no client can read a value that a crash could
erase.

That design predicts something testable: with one shard there is never a
second writer to batch with, so nothing should change. Five alternating runs
per cell ([figure 3](bench/index.html#e8-sync-vs-group-delay0)):

| | sync, 1 shard | group, 1 shard | sync, 16 shards | group, 16 shards |
|---|---|---|---|---|
| ops/s, this disk | 28.4k | 28.1k | 32.8k | **65.8k** |
| p99, this disk | 6.6 ms | 6.6 ms | 10.0 ms | **6.4 ms** |
| ops/s, +1 ms per fsync | 3.1k | 3.0k | 3.2k | **12.0k** |
| records per fsync | 1.00 | 1.00 | 1.00 | ~3 |

One shard: no change. Sixteen shards: about twice the durable throughput on
this disk and almost four times on the slow one.

The stack samples moved the way the change predicts, but not all the way.
Waits for the log lock went from 196 to 2, and 174 samples were now waiting
for a shared fsync. Still, 1,260 were waiting for shard locks, because a
writer holds its shard until its record is durable. That rule is what keeps
readers from seeing a value a crash could erase, so loosening it is a design
decision, not a free speedup.

## Was sharding ever the problem?

No. I ran the store with no network at all: threads calling it directly in
one process, same keys and request mix. With one thread, 16 shards were no
faster (and on plain reads slightly slower, within noise), which is what an
uncontended lock should cost. With 4 threads on 4 CPUs, 16 shards did 8.47M
reads per second against 2.12M for one shard, and 3.31M vs 1.10M with 20%
INCR ([figure 9](bench/index.html#inproc)). Over TCP the server never got
near those rates, so the shard locks were not what limited it in memory
mode. They only mattered once something slow, the fsync, happened while one
was held.

## What I got wrong along the way

* **An event loop was not faster.** I expected a single-threaded epoll
  server to beat a thread per connection. It ran at about 68k ops/s against
  336k, with its one core at 100%. I first blamed an idle-timeout sweep and
  redundant `epoll_ctl` calls, fixed both, and measured again: still 68k.
  Sampling stacks with gdb put most of the time inside `send()`. On loopback
  the sender's system call also runs the receiver's TCP processing, so one
  thread serializes all of it. With 16 requests per batch the event loop
  reached about 700k. Thread per connection stays the default.
* **ThreadSanitizer found a durability bug my tests missed.** Log rotation
  installed the new file before taking the sync lock, so a group-commit
  leader could fsync the new file and acknowledge writes still sitting
  unsynced in the old one. A stress test I wrote afterwards did *not* catch
  the bug when I put it back, so the sanitizer run is what guards it.

## Alternative explanations I could not rule out

* The original host's disk is unknown. Its sync gap (7,109 vs 4,907) did not
  reproduce here, where `fdatasync` takes about 50 µs at the median. The
  1 ms sleep shows the same mechanism, but it is not a model of that disk.
* Client and server share 4 CPUs. At 50 clients that is 100 busy threads.
* In sync and group modes the server burns more than one core at 50 clients.
  strace puts most of its syscall time in `futex`, which points at mutex and
  condition-variable wakeups, but I have not measured CPU time per function.

## Loosening the rule, carefully

Pipelined writes were the next problem. With 16 requests in flight per
connection, each write still waited for its own fsync, and Redis
(`appendfsync always`) was about seven times faster on durable writes
through the same client. Running a connection's buffered requests as one
batch with one fsync wait helped less than I expected: 82k to 123k ops/s
with 50 clients, and only 3.3 records per fsync. The lock counters said why.
The batch held its shards across the fsync, so the other connections queued
behind it.

So I changed the rule I had defended above. A write now applies right away
and stores the log sequence number (LSN) of its record in the entry, drops
its locks, and waits for that LSN to be durable before replying. A read
waits for the LSN of whatever it read, or the shard's newest write if the key
is missing (it might be missing because of a delete that is not on disk yet).
Reads of durable data wait for nothing. The guarantee is the same as before;
the bookkeeping is what I had called too easy to get wrong. To check it I
broke it on purpose four ways: a reader that ignores the entry's LSN, one
that ignores a pending delete, a snapshot that does not wait, and a writer
that replies early. A test failed each time.

At depth 16 with 50 clients that took durable throughput to 497k ops/s, with
19 records per fsync and a p99 of 6.1 ms instead of 16.5
([figure 10](bench/index.html#pipeline)). It also fixed the one-shard case
the old design predicted: group mode went from equal to sync mode to 3.4x
faster. In a rerun with each server pinned to two CPUs, Redis was still
ahead at that depth, 514k vs 378k, using one command thread
([figure 6](bench/index.html#redis)).

## Next experiment

Several event loops now work (`--loops`, one `SO_REUSEPORT` socket each),
but with 50 connections the kernel's hash spreads them unevenly between two
loops, so throughput varied from 161k to 244k ops/s between runs
([figure 11](bench/index.html#loops)). Handing accepted connections to the
least-loaded loop would show whether that spread, not the loops, is the
limit.

## Reproduce

```bash
cmake -S . -B build && cmake --build build -j
python3 bench/run.py --shards 1 16 --clients 50 --hot 0 --mixed 1 \
  --modes sync group --ops 20000 --repeats 5
python3 bench/run.py --shards 1 16 --clients 50 --hot 0 --mixed 1 \
  --modes sync group --ops 20000 --repeats 5 \
  --server-arg=--fsync-delay-us --server-arg=1000
python3 bench/report.py
```
