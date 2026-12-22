# FlashKV

[![test](https://github.com/devpatel122003/flashkv/actions/workflows/test.yml/badge.svg)](https://github.com/devpatel122003/flashkv/actions/workflows/test.yml)

FlashKV is a key/value server in C++20 for one machine. It keeps data in
sharded in-memory hash maps, makes writes durable with a checksummed
write-ahead log and snapshots, survives `kill -9` and simulated power loss,
and speaks both its own framed protocol and the basic Redis protocol, so
`redis-cli` and `redis-benchmark` work against it.

It is also a measurement project. It ships with a benchmark lab (native load
generator, repeated and order-alternated runs, lock-wait counters, stack
sampling, an interactive report) that was built to answer one question:
**why did 16 shards look slower than 1?**

![Animated terminal recording: pipelined commands, an expiring key, compaction, kill -9, restart, recovered values](docs/demo/demo.gif)

*A recording of a real run of `sh docs/demo/demo.sh`, slowed so each line
can be read (the run takes about 1.6 s; [timestamps](docs/demo/demo.timing.txt)).
Six commands go out in one write, a key gets a 1-second TTL, the log is
compacted, the server is killed with `SIGKILL` and restarted: the counter
survives and the expired key stays gone.*

## Contents

- [Why this project exists](#why-this-project-exists)
- [Results at a glance](#results-at-a-glance)
- [What the investigation found](#what-the-investigation-found)
- [What this means in practice](#what-this-means-in-practice)
- [How it works](#how-it-works)
- [Durability guarantees](#durability-guarantees)
- [How correctness is checked](#how-correctness-is-checked)
- [Quick start](#quick-start)
- [Commands and server flags](#commands-and-server-flags)
- [Reproducing the benchmarks](#reproducing-the-benchmarks)
- [Repository layout](#repository-layout)
- [Limitations](#limitations)
- [License](#license)

## Why this project exists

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
4-CPU Linux VM over loopback, from raw data in [bench/runs/](bench/runs/).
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

The full method, every table and the open questions are in
[BENCHMARKS.md](BENCHMARKS.md).

## How it works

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

Design decisions and rejected alternatives: [docs/DESIGN.md](docs/DESIGN.md).
File format and recovery rules: [docs/DURABILITY.md](docs/DURABILITY.md).
Start reading the code at [store.cpp](store.cpp) (`Store::attempt`) and
[persist.cpp](persist.cpp) (`Log::recover`, `Log::waitDurable`).

## Durability guarantees

| Mode | A reply means | Cost |
|---|---|---|
| `memory` | applied in memory only | fastest; nothing survives a restart |
| `buffered` | written to the OS, not synced | survives a process crash, not power loss |
| `sync` | covered by its own `fdatasync` | one fsync per write, in series |
| `group` | covered by an `fdatasync` shared with concurrent writers | same guarantee as `sync`, far higher throughput |

In `sync` and `group` modes no client ever reads a value, or the absence of a
key, that a crash could undo. If an fsync fails, the request gets
`ERR storage` (outcome unknown), every later write is refused, and reads keep
working. The torn-write and corruption rules are in
[docs/DURABILITY.md](docs/DURABILITY.md).

## How correctness is checked

| Check | What it covers |
|---|---|
| Unit and model-based tests | Commands, expiry, eviction and batching checked against a simple reference model over random sequences (202,735 checks in the store suite) |
| Crash tests | `kill -9` during writes; an exception injected at every named compaction step; torn tails cut at every byte; bit flips; sequence gaps; full disk and failed fsync through a fault-injecting I/O layer |
| Power-loss simulation | An in-process disk that keeps only what was synced, then replays prefixes of unsynced writes and directory operations: 7,988 disks, no lost acknowledged write. It found two real recovery bugs, both fixed |
| Fuzzing | libFuzzer targets for the native decoder, the RESP decoder, command execution and recovery from damaged files; minimized corpora replay in every test run |
| Sanitizers | Every C++ suite and the server integration tests under AddressSanitizer + UndefinedBehaviorSanitizer and under ThreadSanitizer; any report fails the run |
| Integration tests | 43 tests against the real server binary over TCP, run for each connection model (threads, one event loop, several loops, unbatched) |
| Coverage | 92% of lines in the server and library |

All of these run in CI ([.github/workflows/test.yml](.github/workflows/test.yml)).
ThreadSanitizer and the power-loss simulation each found bugs that ordinary
tests missed, including a log-rotation race that could acknowledge a write
before it was synced.

## Quick start

Needs Linux, a C++20 compiler (GCC 13 tested), CMake 3.16+, zlib headers and
Python 3.10+ (standard library only).

```bash
git clone https://github.com/devpatel122003/flashkv.git
cd flashkv
cmake -S . -B build && cmake --build build -j
```

Run the tests:

```bash
ctest --test-dir build --output-on-failure
```

Start a durable server and talk to it:

```bash
build/server --shards 16 --path data/db --mode group
```

```bash
python3 client.py SET counter 9 && python3 client.py INCR counter
```

Or use the Redis tools:

```bash
redis-cli -p 16379 SET greeting hello && redis-cli -p 16379 GET greeting
```

```bash
redis-benchmark -p 16379 -t set,get,incr -n 100000 -c 50 -q
```

Stop it with Ctrl+C, then remove the data with `rm -r data`. Without
`--path` the server is memory-only.

Run the demos (each starts its own server and deletes its data):

```bash
sh docs/demo/demo.sh
```

```bash
python3 client.py demo
```

Sanitizers, coverage (needs `pip install gcovr`) and fuzzing (needs clang,
see [fuzz/README.md](fuzz/README.md)):

```bash
sh sanitize.sh
```

```bash
sh coverage.sh
```

## Commands and server flags

`SET key value`, `GET key`, `DEL key`, `EXPIRE key seconds`, `TTL key`,
`INCR key`, `MGET key...`, `SNAPSHOT`, `STATS`. Native frames are a 4-byte
big-endian length and up to 65,536 bytes of whitespace-separated tokens.
Missing keys read as `(nil)`. RESP clients get the same commands in their
basic form plus `PING`. Full rules: [docs/DESIGN.md](docs/DESIGN.md).

| Flag | Default | Meaning |
|---|---|---|
| `--mode` | `sync` with a path, else `memory` | `memory`, `buffered`, `sync`, `group` |
| `--path` | none | data directory prefix, e.g. `data/db` |
| `--shards` | 1 | number of lock-protected hash shards |
| `--maxmemory` | 67108864 | key and value bytes allowed |
| `--evict` | `reject` | `reject`, `lru`, `lfu` (approximate, sampled) |
| `--max-conns` / `--idle-ms` | 64 / 2000 | connection cap, idle and slow-reader timeout |
| `--compact-bytes` | 67108864 | background compaction threshold, 0 = off |
| `--group-batch` / `--group-wait-us` | 0 / 0 | group commit caps |
| `--port` | 16379 | loopback port |
| `--event-loop` / `--loops` | off / 1 | epoll server instead of a thread per connection; N loops |
| `--no-pipeline-batch` | off | handle pipelined requests one at a time |

`STATS` reports keys, memory, fsync counts, records per fsync and lock-wait
times, which is how most of the findings above were measured.

## Reproducing the benchmarks

```bash
python3 bench/run.py --profile smoke      # about 30 s
python3 bench/report.py                   # regenerate BENCHMARKS.md tables and the report
```

Every run writes `bench/runs/<time>-<label>/` with raw results and a
`meta.json` recording the commit, build flags, compiler, kernel, CPU, seed
and exact command. [BENCHMARKS.md](BENCHMARKS.md) lists the command for each
experiment; `--server-cpus` and `--client-cpus` pin both sides with
`taskset`, and `--target redis` drives a local `redis-server` through the
same load generator. The tables in BENCHMARKS.md and the
[report](https://devpatel122003.github.io/flashkv/docs/bench/) are generated from the raw runs; no number is
typed in by hand.

## Repository layout

| Path | Contents |
|---|---|
| `server.cpp`, `protocol.*`, `store.*`, `persist.*` | the server, wire protocols, sharded store, log and recovery |
| `loadgen.cpp`, `client.py` | native load generator and a small Python client |
| `tests/` | C++ unit, model, crash and power-loss tests; Python integration tests |
| `fuzz/` | libFuzzer targets and corpora |
| `bench/` | benchmark runner, report generator, profiles and every raw run |
| `docs/` | design, durability, the generated report and the demo |

## Limitations

- One machine, loopback only. No replication, authentication or TLS.
- Keys and values cannot contain whitespace (version 1 protocol).
- Power loss is simulated in-process, not tested on hardware; the guarantees
  assume the disk honours `fdatasync`.
- All benchmarks ran on one 4-CPU VM with client and server on the same host;
  absolute numbers are specific to it.

## License

MIT. See [LICENSE](LICENSE).
