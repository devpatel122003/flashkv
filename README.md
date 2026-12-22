# FlashKV

[![test](https://github.com/devpatel122003/flashkv/actions/workflows/test.yml/badge.svg)](https://github.com/devpatel122003/flashkv/actions/workflows/test.yml)

FlashKV is a key/value server in C++20 for one machine: sharded in-memory
hash maps, a checksummed write-ahead log with snapshots, crash recovery, and
both its own framed protocol and the basic Redis protocol (`redis-cli` and
`redis-benchmark` work against it). It comes with a benchmark lab built to
answer one question: **why did 16 shards look slower than 1?**

![Animated terminal recording: pipelined commands, an expiring key, compaction, kill -9, restart, recovered values](docs/demo/demo.gif)

*A real run of `sh docs/demo/demo.sh`, slowed so each line can be read: six
pipelined commands, a key with a 1-second TTL, compaction, `kill -9`,
restart. The counter survives and the expired key stays gone.*

## Choose a durability test

Take one write from [the client examples](docs/USAGE.md) and identify when its acknowledgement is sent in [the recovery policy](docs/DURABILITY.md). Then choose a matching failure case in [the testing guide](docs/TESTING.md). A clean restart exercises log replay. A process kill also exercises interrupted writes. Neither simulates losing the operating system’s page cache.

## Why

Sharding should let threads working on different keys stop waiting for each
other, yet FlashKV's first benchmark showed 16 shards slower than 1 (14,684
vs 16,670 ops/s in memory, 4,907 vs 7,109 with an fsync per write). Instead
of guessing, this version made the benchmark trustworthy, changed one factor
at a time, and added counters showing where threads wait.
[The full story](docs/FINDINGS.md).

## Results

Medians of 5 to 7 repeated runs on one 4-CPU Linux VM over loopback, from
the raw data in [bench/runs/](bench/runs/). Charts:
[interactive report](https://devpatel122003.github.io/flashkv/docs/bench/).

| Finding | Number |
|---|---|
| The old slowdown in memory mode was the Python benchmark client, not the shards | client capped near 10.5k ops/s; a native client drove the same server at about 232k |
| Sharding works when nothing else limits it | 4 threads, no network: 8.47M reads/s with 16 shards vs 2.12M with 1 |
| Durable mode had a lock convoy: writers held their shard lock while queueing for the log and its fsync | 89% of writes waited for the log lock |
| Group commit (writers share an fsync) | 32.8k to 65.8k durable ops/s with 16 shards |
| Pipelined durable writes share one fsync, with locks released before it | **82.4k to 497k ops/s** at 50 clients, same guarantee to readers |
| Crash safety | every acknowledged write survived `kill -9` and 7,988 simulated power losses |

## Quick start

Needs Linux, a C++20 compiler (GCC 13 tested), CMake 3.16+, zlib headers and
Python 3.10+.

```bash
git clone https://github.com/devpatel122003/flashkv.git
cd flashkv
cmake -S . -B build && cmake --build build -j
```

```bash
ctest --test-dir build --output-on-failure
```

```bash
build/server --shards 16 --path data/db --mode group
```

```bash
redis-cli -p 16379 SET greeting hello && redis-cli -p 16379 GET greeting
```

## Follow a write through the server

| Question | Implementation | Focused test |
| --- | --- | --- |
| How are incoming bytes parsed? | [Protocol](protocol.cpp) | [Protocol cases](tests/test_protocol.cpp) |
| How does the key change in memory? | [Store](store.cpp) | [Store cases](tests/test_store.cpp) |
| What gets written and reconstructed at restart? | [Persistence](persist.cpp) | [Persistence cases](tests/test_persist.cpp) |
| What does a client observe across requests? | [Server](server.cpp) | [Server integration](tests/test_server.py) |

For a failed restart, first determine whether the client received an acknowledgement. Next identify the configured durability policy and the last recoverable record. Keep a copy of the original data directory before reproducing a failure in a disposable copy. The [power-loss cases](tests/test_powerloss.cpp) cover a different failure boundary from closing a TCP connection.

After configuring the build, `ctest --test-dir build -N` lists the registered tests without executing them. Use that list to select a case before running the complete suite.

## Documentation

| Page | What is in it |
|---|---|
| [docs/FINDINGS.md](docs/FINDINGS.md) | the question, what the investigation found, and practical lessons |
| [BENCHMARKS.md](BENCHMARKS.md) | method, every table, confounders, commands to reproduce each experiment |
| [docs/DESIGN.md](docs/DESIGN.md) | architecture, requirements, key decisions and rejected alternatives |
| [docs/DURABILITY.md](docs/DURABILITY.md) | what each acknowledgement mode guarantees, file format, recovery rules |
| [docs/USAGE.md](docs/USAGE.md) | building, running, commands, every server flag, the demos |
| [docs/TESTING.md](docs/TESTING.md) | unit, crash, power-loss, fuzz, sanitizer and coverage checks |

## Limitations

- One machine, loopback only. No replication, authentication or TLS.
- Keys and values cannot contain whitespace.
- Power loss is simulated in-process, not tested on hardware.
- Benchmarks ran on one 4-CPU VM with client and server on the same host.

## License

MIT. See [LICENSE](LICENSE).
