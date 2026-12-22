# Interview notes

Everything here ran on one 4-CPU Linux VM over loopback with synthetic
workloads. Nothing is deployed and nothing has served real traffic. The
event-loop server and group-commit caps are experiment options, not
defaults; sync and group modes are tested (unit, crash-point, kill -9, ThreadSanitizer, fuzzing) and power
loss is simulated in-process, not tested on hardware.

## 30-second pitch

FlashKV is a small C++20 key/value server I used to answer one question: why
did 16 shards look slower than 1? With repeated runs and a native load
generator, the memory-mode slowdown turned out to be the Python benchmark
client. The real effect was in durable mode: writers queued for one log lock
while holding their shard locks, which hurt tail latency. Group commit let
writers on different shards share one fsync and doubled durable throughput
with 16 shards, while one shard stayed the same, which is what the design
predicted. Then pipelined writes shared one fsync wait and writers stopped
holding shard locks during it, with reads waiting on the log position they
saw: 82k to 497k durable ops/s at pipeline depth 16.

## Two-minute architecture walk

1. **Wire.** Each request is a 4-byte length and up to 64 KiB of tokens. A
   thread per connection reads a frame, runs it and writes the reply, so
   replies stay in order. Limits: 64 connections, a 2-second idle and
   slow-reader timeout, one reply in flight per connection.
2. **Store.** Keys hash to shards, each an `unordered_map` behind a mutex.
   A command locks the shards it touches once each, in ascending order, so
   `MGET b a` and `MGET a b` cannot deadlock and an `MGET` sees one instant.
3. **Log.** A write takes the log lock, checks the memory cap and appends a
   record holding the key's full new state and absolute expiry, with a
   CRC32 and a log sequence number (LSN). Sync mode fsyncs under the lock.
   Group mode applies the change, stores the LSN in the entry, releases every
   lock and waits for a shared fsync before replying. A read waits for the
   LSN of what it read, so nobody sees data a crash could undo.
4. **Recovery.** A manifest names the current snapshot and the previous one.
   Recovery validates a snapshot completely before using it, falls back to
   the previous one if it is damaged, replays segments checking that the
   sequence numbers have no gaps, truncates only a torn tail, and refuses
   anything else.
5. **Compaction.** Rotate to a new segment under the log lock, then copy
   shards one at a time while writes continue. That is safe because every
   record holds full state, so replaying the new segment over the copy gives
   the right answer either way.

## Bottleneck analysis

| Setting | What limited it | Evidence |
|---|---|---|
| Version 1 benchmark | Python client (GIL, interpreter) | ~10.5k ops/s client ceiling vs ~232k with the native client on the same server |
| Memory mode, native client | kernel loopback TCP and scheduling on 4 shared CPUs; shard count irrelevant | 1 vs 16 shards overlap in every cell |
| Sync mode | one fsync per write, serialized under the log lock | records per fsync = 1.00; 89% of writes waited for the log lock with 16 shards |
| Sync mode, stack samples | the same convoy, seen directly | 16 shards, +1 ms fsync: 1,284 of 1,514 thread-samples waiting on a shard lock, 196 on the log lock |
| Group mode, 16 shards (first version) | fsync latency, shared by ~3 writers; readers still wait on shards held until durable | 65.8k ops/s, 3.0 records per fsync; 1,260 of 1,500 samples still on shard locks |
| Group mode, depth 16, batched, locks held | the batch holding its shards across the fsync | 123k ops/s, 3.3 records per fsync, 76 s of shard-lock wait per run summed over threads |
| Group mode, depth 16, locks released | fsync rate, shared by ~19 records | 497k ops/s, 19.3 records per fsync |
| Store alone, no network | shard locks, as designed | 4 threads: 16 shards 8.47M vs 1 shard 2.12M reads/s |
| Event loop, depth 1 | one thread doing every `send()`, which on loopback also runs the receiver's TCP path | 68k ops/s at 100% of one core; gdb samples mostly in `send()` |
| Two event loops, pinned to 2 CPUs | uneven split of connections by the kernel's hash | 200k ops/s median, 161k to 244k across runs |

## Costs at 10x load

Measured: about 155 bytes of RSS per key for 26 bytes of key and value
(the per-entry LSN added 16, packing the LRU clock removed them), and
about 1.0 s to replay a 1M-key log (0.54 s from a snapshot). The rest is
arithmetic from those numbers, not a measurement.

* **10x keys (10M).** About 1.5 GB RSS at the measured overhead. Log replay
  would be on the order of 10 s if it scales linearly, which I have not
  tested. Recovery also reads each file fully into memory, so peak memory at
  startup would be higher than steady state. Bigger compaction thresholds
  trade restart time for less write amplification.
* **10x clients (500+).** The 64-connection cap rejects them today. A thread
  per connection at 500 connections means 500 stacks and much more context
  switching; that is where the event loops (`--loops`) start to pay, since
  one loop alone cannot do the per-request `send()` work.
* **10x durable writes.** Sync mode is capped by fsync rate. Group commit
  scales with the number of writers on different shards, so more shards and
  more concurrent writers help, and pipelined writes on one connection now
  share a wait. A slow disk is where `--group-wait-us` started to help
  (+11% at 500 µs with 1 ms fsyncs, ranges overlapping).

## Five hard questions

**1. How do you know the 16-shard slowdown wasn't real?**
In memory mode I ran each cell 7 times in alternating order, then changed
one factor at a time. With the Python client, 1 vs 16 shards overlapped every
time, and on 2 CPUs the 1-shard runs alone ranged from 12.9k to 17.9k ops/s,
wider than the original gap. The native client showed the server could do
about 22 times more, so the benchmark was measuring the client. In sync mode
the effect was real, just in the tail rather than in throughput.

**2. Writers release their locks before the fsync. How can a reader not see undurable data?**
Every entry remembers the log sequence number of its last write, and every
shard remembers its newest one. A read waits until the LSN of what it
returned is durable, or the shard's newest LSN if the key was missing,
because the key might be missing due to a delete that is not on disk yet.
If that fsync fails the read gets `ERR storage`, since what it saw may not
survive. The first version simply kept the shard locked until durable,
which was easy to reason about but meant one shard never batched and a
pipelined batch blocked everyone else on its shards. The tests were checked
by breaking the rule four ways (reader ignores the entry LSN, reader ignores
a pending delete, snapshot does not wait, writer replies early); each one
failed a test.

**3. What happens if the disk fills up or fsync fails?**
The write gets `ERR storage`, which means "outcome unknown": the record may
be in the file. From then on every write is refused and reads keep working,
so memory never gets ahead of what might be on disk. Tests inject `ENOSPC` on
write and `EIO` on fsync through a wrapper around the system calls, then
restart and check that every acknowledged write is still there.

**4. How do you tell a torn write from corruption?**
Only the end of the newest segment may be torn: an incomplete header or body,
or all zeros. That gets truncated. A complete record with a bad checksum
stops recovery even if it is the last one, because in sync mode it may
already have been acknowledged. Each record also has an inverted length and a
sequence number, so a garbage length or a missing record is caught. The torn
tail test cuts the last record at every byte.

**5. What did ThreadSanitizer find, and why didn't your tests?**
During rotation the new segment's file descriptor was installed before the
sync lock was taken, so a group-commit leader could fsync the new file and
mark records in the old file as durable. Tests check the state after an
acknowledgement, and by then the rotation had already synced the old file,
so the window closed before the check. I wrote a stress test afterwards and
it did not catch the bug when I reintroduced it, so I kept the sanitizer in
CI as the guard.

## Resume bullets (draft, private)

* Investigated why a sharded C++20 key/value store looked slower with 16
  shards than 1: a native load generator showed the Python benchmark client
  capped at about 10.5k ops/s, and lock-wait counters showed durable writes
  queueing for a single log lock while holding their shard locks.
* Added group commit so writers on different shards share one fdatasync,
  doubling durable throughput with 16 shards (median 65.8k vs 32.8k ops/s over
  5 runs) without letting clients read data a crash could erase; ThreadSanitizer
  caught a log-rotation race that could have acknowledged unsynced writes.
* Raised durable throughput at pipeline depth 16 from 82k to 497k ops/s by
  batching each connection's pipelined writes behind one fsync wait and
  releasing shard locks before it, with reads waiting on the log position of
  the value they returned; tests fail if any of the four waits is removed.
