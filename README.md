# FlashKV

A small key/value server in C++20 for one machine: sharded in-memory state,
a checksummed write-ahead log with snapshots, and a benchmark lab built to
answer one question: **why were 16 shards slower than 1 on my workload?**

![Animated terminal recording of the demo: pipelined commands, an expiring key, kill -9, restart, recovered values](docs/demo/demo.gif)

The demo above is a recording of a real run of `sh docs/demo/demo.sh`,
slowed so each line can be read; the run itself takes about 1.6 s
([timestamps](docs/demo/demo.timing.txt), [transcript](docs/demo/demo.txt),
[still image](docs/demo/demo.png), re-record with `python3 docs/demo/record.py`). It pipelines `SET`, `GET` and `INCR`,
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
1 shard unchanged.** Later changes let pipelined writes share one fsync wait
and stopped writers holding shard locks during it, which took durable
throughput at pipeline depth 16 from 82k to 497k ops/s (50 clients) without
letting any client read data a crash could undo.
[Method, tables and caveats](BENCHMARKS.md) ·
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

Sanitizers, line coverage (92% of server and library lines when last run;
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
  C[Clients] -->|"4-byte length + tokens,<br/>or RESP"| S["server.cpp<br/>thread per connection<br/>(--event-loop: epoll loops)"]
  S --> P["protocol.cpp<br/>FrameDecoder / RespDecoder,<br/>parseCommand"]
  P --> R["Store::run<br/>lock shards once each,<br/>ascending order"]
  R -->|reads| M[("16 shards<br/>unordered_map")]
  R -->|writes| L["log lock<br/>capacity check, append"]
  L --> W["Log (persist.cpp)<br/>sync: fdatasync under lock<br/>group: shared fdatasync,<br/>replies wait for their LSN"]
  W --> F[("db.log.N segments<br/>db.snap.N, db.manifest")]
  T["maintenance thread<br/>expiry sweep, compaction"] --> M
  T --> W
```

* [docs/DESIGN.md](docs/DESIGN.md): requirements, command semantics, the
  group-commit decision, and why reads wait on log positions.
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
| `--event-loop` / `--loops` | off / 1 | epoll server instead of a thread per connection; N loops, each with its own `SO_REUSEPORT` socket |
| `--no-pipeline-batch` | off | handle pipelined requests one at a time (version 1 behaviour) |

## Limitations

* Single machine, loopback only. No replication, authentication or TLS.
* Keys and values cannot contain whitespace (version 1 protocol).
* Crash tests cover process crashes. Power loss is simulated in-process
  (about 8,000 simulated disks, [details](docs/DURABILITY.md)), not tested on
  hardware; the sync and group guarantees assume the disk honours `fdatasync`.
* With 16-deep pipelines Redis (`appendfsync always`) was still 1.1-1.4x
  faster on durable writes in a pinned comparison, and FlashKV used two CPUs
  to Redis's one command thread.
* The event-loop server is not the default. With several loops the kernel
  spreads connections by hash, so a few connections can land unevenly.
* Benchmarks ran on one 4-CPU virtual machine with client and server on the
  same host.

## Development

```bash
sh sanitize.sh
```

runs every C++ suite, then the Python server tests against a sanitized server
binary, under AddressSanitizer + UndefinedBehaviorSanitizer and then
ThreadSanitizer; any sanitizer report from the server fails the run. Formatting is `clang-format` (LLVM style) for C++ and
`ruff format` / `ruff check` for Python. CI runs the deterministic suite and a
benchmark smoke test; the full benchmark profiles are manual
(see [.github/workflows/test.yml](.github/workflows/test.yml)).

GitHub shows `docs/bench/index.html` as source. To serve it as a page, set
Settings > Pages > Source to "GitHub Actions" and run the `pages` workflow
([.github/workflows/pages.yml](.github/workflows/pages.yml)); until then,
open the file locally.
