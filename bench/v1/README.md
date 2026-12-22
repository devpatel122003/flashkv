# Version 1 measurements (preserved as recorded)

This is the original BENCHMARKS.md, kept unchanged below for reference. The raw file moved from `results.jsonl` to `bench/v1/results.jsonl`. These numbers come from a default CMake build, which meant `-O0`, and the Python client; see the top-level BENCHMARKS.md for why that matters.

---


All 48 load configurations completed 10,000 operations each. A synchronized log serializes writes even with 16 shards.

Run `python client.py bench 10000` after setup. GCC 14.2, Python 3.12, default CMake build. 10,000 operations per configuration after 100 SETs. Seed 42 plus client index. Uniform or 90% key zero, reads or 20% INCR, memory or sync. CPU is server ticks and RSS is KiB. Client scheduling and serialized log writes affect throughput.

One measured pass per configuration on shared Linux x86-64, AMD EPYC 9V74 with a two-CPU quota. Python 3.12.14 where used. Other tests ran concurrently, so latency is illustrative. No Git revision was created. Source bundle SHA-256 (ordered inputs excluding results and generated documentation) is `eb5c55151a1982679c9e14850f4c75a952c135f8896609220b187bade4475445`.

[Full machine-readable output](results.jsonl) contains 48 records. The first three records follow.

```json
[
  {
    "shards": 1,
    "clients": 1,
    "hot": false,
    "mixed": false,
    "sync": false,
    "n": 10000,
    "ops_sec": 26127.43282260514,
    "p99_ms": 0.14923038010238088,
    "rss_kib": 1912,
    "cpu_ticks": 17
  },
  {
    "shards": 1,
    "clients": 1,
    "hot": false,
    "mixed": false,
    "sync": true,
    "n": 10000,
    "ops_sec": 29650.313248873328,
    "p99_ms": 0.08547788983605642,
    "rss_kib": 1940,
    "cpu_ticks": 17
  },
  {
    "shards": 1,
    "clients": 1,
    "hot": false,
    "mixed": true,
    "sync": false,
    "n": 10000,
    "ops_sec": 25919.74948002565,
    "p99_ms": 0.17278639998494327,
    "rss_kib": 1916,
    "cpu_ticks": 16
  }
]
```
