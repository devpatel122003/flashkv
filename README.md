# FlashKV

FlashKV is a small database that stores values under names called keys. It keeps them in memory for quick access and can log changes to disk so they survive a restart.

## Try a simple example

Think of a counter and a temporary access code. The demo increases the counter from 5 to 7, lets a second key expire, then kills and restarts the server.

**What to look for**

The final line should read `7 (nil)`. The counter survived and the expired key is absent. The demo starts its own local server on port 16379.

## Get the code

If you already have the implementation branch, skip this step. Otherwise, install Git and run

```bash
git clone --branch implementation https://github.com/devpatel122003/flashkv.git
cd flashkv
```

## Run the demo

Use Linux, C++20, CMake, zlib development headers and Python 3.12. From this folder in Bash, run the following commands in order. 
 
```bash
cmake -S . -B build && cmake --build build -j2
python3 client.py demo
```

The pipeline prints OK, 5, 6, OK, 1, OK, 7. After a forced restart, expect 7 (nil). Start `build/server 16 data.aof`, then use `python3 client.py SET counter 9` and `python3 client.py INCR counter`. Omit the path for memory-only mode. A third argument selects buffered mode. Run `sh sanitize.sh` for separate address/undefined and thread checks. Pass 1000000 to the benchmark for a larger run.

Each frame is a four-byte big-endian length and 1–65536 bytes of whitespace-separated tokens. Replies have the same framing. One thread per accepted client, maximum 64 clients, two-second socket idle timeout, one response in flight. SET key value clears TTL. GET and MGET use (nil) for absent values, so reserve that string. DEL and EXPIRE key seconds return 1 on change and 0 if missing. TTL returns seconds, -1 without expiry and -2 if absent. INCR starts at zero and rejects invalid or overflowing signed integers. SNAPSHOT takes all shard locks. Capacity is 64 MiB of key/value bytes excluding overhead.

The single writer serializes mutations, including capacity accounting. Sync mode waits for fdatasync. Buffered acknowledgements can be lost on a host crash. Records use native-endian length, inverse length and CRC32 followed by resolved state. Only incomplete tails are truncated. Keep the log beside its matching snapshot and never replace only one. The atomic rename lacks directory fsync. The format targets local process recovery. Replication, power-loss testing, binary values and compaction are pending.

## Verification

After stopping the demo, run these commands in the same environment.

```bash
ctest --test-dir build --output-on-failure && python3 client.py demo
python3 client.py bench 10000
```

Stop the server with Ctrl+C if running. Use a disposable working copy for generated state.

## How it works

```text
Loopback TCP → frame reader → ordered shard locks → checked append log → reply
```

Start with [store.cpp](store.cpp) to see how the database handles commands, expiration and recovery.

## Measured results

All 48 load configurations completed 10,000 operations each. A synchronized log serializes writes even with 16 shards.

[Benchmark details](BENCHMARKS.md) · [Raw results](results.jsonl) · [Project requirements](PROJECT.md)
