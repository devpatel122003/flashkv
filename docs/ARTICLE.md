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
* In sync and group modes the server burns more than one core at 50 clients,
  probably on contended mutex and condition-variable wakeups. I have not
  profiled that.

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

## Next experiment

FlashKV makes each connection's pipelined writes durable one at a time, so
with 16-deep pipelines Redis (`appendfsync always`) is about seven times
faster on durable writes through the same client. Letting one connection's
queued writes share an fsync, while still replying in order, is the next
thing to try.
