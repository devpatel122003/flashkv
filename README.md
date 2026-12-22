# FlashKV

A small key/value server in C++20 for one machine: sharded in-memory state,
a checksummed write-ahead log with snapshots, and a benchmark lab built to
answer one question: **why were 16 shards slower than 1 on my workload?**

![Terminal recording of the demo: pipelined commands, an expiring key, kill -9, restart, recovered values](docs/demo/demo.png)

The demo above is real output from `sh docs/demo/demo.sh`
([transcript](docs/demo/demo.txt)). It pipelines `SET`, `GET` and `INCR`,
gives one key a 1-second TTL, compacts the log, writes once more, kills the
server with `SIGKILL`, restarts it, and reads back: the counter survives, the
expired key stays gone.

## The result

Sixteen shards were not slower in general. In memory mode the old benchmark
was measuring its Python client, and 1 vs 16 shards were within noise. With
an fsync per write, 16 shards had a worse p99 because writers queued for the
one log lock while holding their shard locks. **Group commit, which lets
writers on different shards share an fsync, doubled durable throughput with
16 shards (median 65.8k vs 32.8k ops/s, 5 alternating runs each) and left
1 shard unchanged.** [Method, tables and caveats](BENCHMARKS.md) ·
[interactive charts](docs/bench/index.html) ·
[raw data](bench/runs/).

## Quick start

Needs Linux, a C++20 compiler (GCC 13 tested), CMake 3.16+, zlib headers and
Python 3.10+ (standard library only).

```bash
git clone https://github.com/devpatel122003/flashkv.git
cd flashkv
cmake -S . -B build && cmake --build build -j
```

Run the tests (unit, model-based, crash and corruption, simulated power
loss, integration, fuzz corpora):

```bash
ctest --test-dir build --output-on-failure
```

Sanitizers, line coverage (91% of server and library lines when last run;
needs `pip install gcovr`) and fuzzing (needs clang, see
[fuzz/README.md](fuzz/README.md)):

```bash
sh sanitize.sh
```

```bash
sh coverage.sh
```

Run the demos. Both start their own server on a free or fixed loopback port
and delete their data when done.

```bash
python3 client.py demo
```

```bash
sh docs/demo/demo.sh
```

Start a server yourself and talk to it:

```bash
build/server --shards 16 --path data/db --mode group
```

```bash
python3 client.py SET counter 9 && python3 client.py INCR counter
```

The server also speaks the basic Redis protocol (RESP) on the same port, so
`redis-cli` and `redis-benchmark` work against it:

```bash
redis-cli -p 16379 SET greeting hello && redis-cli -p 16379 GET greeting
```

```bash
redis-benchmark -p 16379 -t set,get,incr -n 100000 -c 50 -q
```

Stop it with Ctrl+C (SIGTERM and SIGINT stop it cleanly), then remove the
data with `rm -r data`. Without `--path` the server is memory-only. The
version 1 form `build/server 16 data/db [buffered]` still works.

## How it works

```mermaid
flowchart LR
  C[Clients] -->|"4-byte length + tokens,<br/>or RESP"| S["server.cpp<br/>thread per connection<br/>(--event-loop: epoll prototype)"]
  S --> P["protocol.cpp<br/>FrameDecoder / RespDecoder,<br/>parseCommand"]
  P --> R["Store::run<br/>lock shards once each,<br/>ascending order"]
  R -->|reads| M[("16 shards<br/>unordered_map")]
  R -->|writes| L["log lock<br/>capacity check, append"]
  L --> W["Log (persist.cpp)<br/>sync: fdatasync under lock<br/>group: shared fdatasync"]
  W --> F[("db.log.N segments<br/>db.snap.N, db.manifest")]
  T["maintenance thread<br/>expiry sweep, compaction"] --> M
  T --> W
```

* [docs/DESIGN.md](docs/DESIGN.md): requirements, command semantics, the
  group-commit decision and the alternative I rejected.
* [docs/DURABILITY.md](docs/DURABILITY.md): what each acknowledgement mode
  guarantees, the file format, the recovery policy for torn and corrupt
  records, and the compaction steps.
* [BENCHMARKS.md](BENCHMARKS.md): every experiment, with confounders.
* [docs/ARTICLE.md](docs/ARTICLE.md): the investigation as a short write-up.

Start reading at [store.cpp](store.cpp) (`Store::attempt`) for command
handling and locking, then [persist.cpp](persist.cpp) (`Log::recover`,
`Log::waitDurable`) for the log.

## Commands

`SET key value`, `GET key`, `DEL key`, `EXPIRE key seconds`, `TTL key`,
`INCR key`, `MGET key...`, `SNAPSHOT`, `STATS`. Native frames are a 4-byte
big-endian length and 1-65,536 bytes of whitespace-separated tokens. Missing
keys read as `(nil)`, so that string cannot be stored meaningfully. Full rules
are in [docs/DESIGN.md](docs/DESIGN.md).

RESP clients are recognized by their first byte (`*` or a letter; native
frames start with 0x00 or 0x01). They get the same commands in their basic
form (no `SET ... EX`, `DEL` of one key), plus `PING`; `COMMAND` and `CONFIG`
answer with an empty list so the Redis tools start. Pipelined RESP requests
that arrive together are answered with one `send()`. Arguments with
whitespace are rejected with an error, as in the native protocol.

| Server flag | Default | Meaning |
|---|---|---|
| `--mode` | `sync` with a path, else `memory` | `memory`, `buffered`, `sync`, `group` (see DURABILITY.md) |
| `--shards` | 1 | number of lock-protected hash shards |
| `--maxmemory` | 67108864 | key+value bytes allowed |
| `--evict` | `reject` | `reject`, `lru`, `lfu` (approximate, sampled) |
| `--max-conns` / `--idle-ms` | 64 / 2000 | connection cap, idle and slow-reader timeout |
| `--compact-bytes` | 67108864 | background compaction threshold, 0 = off |
| `--group-batch` / `--group-wait-us` | 0 / 0 | group commit caps |
| `--port` | 16379 | loopback port |

## Limitations

* Single machine, loopback only. No replication, authentication or TLS.
* Keys and values cannot contain whitespace (version 1 protocol).
* Crash tests cover process crashes. Power loss is simulated in-process
  (about 8,000 simulated disks, [details](docs/DURABILITY.md)), not tested on
  hardware; the sync and group guarantees assume the disk honours `fdatasync`.
* Pipelined writes on one connection are made durable one at a time, so with
  deep pipelines Redis is several times faster on durable writes.
* The event-loop server is a prototype for experiments and is not the default.
* Benchmarks ran on one 4-CPU virtual machine with client and server on the
  same host.

## Development

```bash
sh sanitize.sh
```

runs every C++ suite under AddressSanitizer + UndefinedBehaviorSanitizer and
then ThreadSanitizer. Formatting is `clang-format` (LLVM style) for C++ and
`ruff format` / `ruff check` for Python. CI runs the deterministic suite and a
benchmark smoke test; the full benchmark profiles are manual
(see [.github/workflows/test.yml](.github/workflows/test.yml)).
