# Profiles

Made with `bench/profile.sh` (strace `-c` over one loadgen run, then 30
all-thread gdb stack samples during a second run; `perf` is not available on
this host). `states.json` is `bench/stacks.py` applied to `stacks.txt.gz`: for
each request thread in each sample, what it was doing.

Throughput in `loadgen.json` was measured **under strace** and is much lower
than in the benchmark runs; use it only to compare against the other
profiles. gdb pauses the process for each sample, so very short runs got
fewer than 30 samples.

| Profile | Server | Load |
|---|---|---|
| sync-1shard-slowdisk | `--shards 1 --mode sync --fsync-delay-us 1000` | 50 clients, 60,000 ops, 20% INCR |
| sync-16shards-slowdisk | `--shards 16 --mode sync --fsync-delay-us 1000` | same |
| group-16shards-slowdisk | `--shards 16 --mode group --fsync-delay-us 1000` | 50 clients, 150,000 ops, 20% INCR |
| threads-depth1 | `--shards 16` (memory) | 10 clients, 400,000 ops, 20% INCR |
| eventloop-depth1 | `--shards 16 --event-loop` (memory) | same |

Thread states (count of thread-samples):

| Profile | shard lock | log lock | group fsync wait | in fdatasync | send | recv |
|---|---|---|---|---|---|---|
| sync-1shard-slowdisk | 1461 | 0 | 0 | 30 | 3 | 5 |
| sync-16shards-slowdisk | 1284 | 196 | 0 | 28 | 2 | 3 |
| group-16shards-slowdisk | 1260 | 2 | 174 | 28 | 6 | 26 |
| eventloop-depth1 | 0 | 0 | 0 | 0 | 27 | 2 |

`threads-depth1` got only 8 samples (24 in recv, 13 in send) and is not in the
table. Syscalls from `strace.txt`: sync mode made 11,901 `fdatasync` calls for
60,000 requests at 20% INCR (one per write); group mode made 9,326 for 150,000
requests (about 3.2 writes per fsync).

[coalesce-test.md](coalesce-test.md) is a separate quick check of one
`send()` per reply instead of two.
