# Using FlashKV

Build, run, talk to the server, and every flag. Durability modes are described in [DURABILITY.md](DURABILITY.md).

## Build and run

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
see [fuzz/README.md](../fuzz/README.md)):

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
basic form plus `PING`. Full rules: [DESIGN.md](DESIGN.md).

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
and exact command. [BENCHMARKS.md](../BENCHMARKS.md) lists the command for each
experiment; `--server-cpus` and `--client-cpus` pin both sides with
`taskset`, and `--target redis` drives a local `redis-server` through the
same load generator. The tables in BENCHMARKS.md and the
[report](https://devpatel122003.github.io/flashkv/docs/bench/) are generated from the raw runs; no number is
typed in by hand.
