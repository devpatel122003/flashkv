# FlashKV | Concurrent in-memory database in C++20

**New repository** — devpatel122003/flashkv
**Release goal** — Demonstrate which workloads benefit from sharding and how persistence changes write latency.

Build from scratch. Use local fixtures and free tools by default. Never commit secrets, personal data, employer code, model weights or restricted datasets.

## Demonstration

Start a local server, pipeline SET, GET and INCR commands, expire one key and restart the process. Verify that durable values return and expired values stay absent.

## Required milestones

1. **Core.** Build a CMake library with std::unordered_map, an injectable clock and unit tests. Define SET, GET, DEL, EXPIRE, TTL, INCR and MGET. Specify missing keys, integer overflow and wrong types. Use absolute expiration timestamps in persisted records. Expire lazily on access and run bounded background cleanup.
2. **Protocol.** Build a loopback TCP server with explicit length framing, a small CLI and a documented request/response schema. Limit frame length, idle time, connections and queued output. Handle split reads, multiple frames, partial writes and disconnects. Preserve response order within a connection. Use bounded worker resources.
3. **Concurrency.** Start with one mutex and allow a configurable shard count. Lock once per atomic key operation. For a consistent MGET, lock relevant shards once in ascending order and restore request order, including duplicate keys. Document the memory cap and return an explicit error when a write exceeds it.
4. **Durability.** Implement a length-framed append-only log with record checksums, a single ordered write path and replay that never re-appends. Persist resolved mutations and absolute expiry. For sync mode, validate, append and sync before acknowledging writes. Stop writes on storage errors. Distinguish a torn final record from corruption in the middle. Specify weaker guarantees for buffered mode. Add a manual snapshot with a consistent cut and replay offset, temporary file and atomic replacement. Keep the original log until recovery is verified.

## Acceptance checks

- [ ] Randomized command sequences match a single-thread reference using a fake clock. Expired keys never reappear after restart.
- [ ] Concurrent INCR produces the expected total. Reversed MGET orders do not deadlock. Exercise malformed frames and slow clients.
- [ ] Test crash recovery after a synced acknowledgement, incomplete final writes, bad interior checksums and failed snapshot creation. Never silently discard valid later entries.
- [ ] Run address/undefined behavior sanitizers and thread sanitizer separately where supported. Include exact commands.

**Benchmark.** Compare 1 and 16 shards at 1, 10 and 50 clients. Separate uniform and hot-key workloads, reads and mixed traffic, sync and memory-only runs. Record operations/sec, p99 latency, RSS and CPU. Start with 10,000 operations and offer a million-operation profile. Explain contention in the log writer. Defer replication and automatic log compaction.

## Release checklist

- [ ] Provide one documented command each for setup, tests, demo and a small benchmark. Prefer native project commands. Include prerequisites, example inputs, expected outputs and cleanup.
- [ ] Run formatting, static checks, unit tests and integration tests. Add CI for the deterministic suite. Stub external services at their boundaries and clearly identify simulated results. Verify the demo from a clean checkout when possible.
- [ ] Put a short demo and an architecture diagram near the top of README. Include the main tradeoff, known limitations and a failure case. Use actual output for screenshots.
- [ ] Supply a reproducible benchmark script and BENCHMARKS.md with dataset, seed, code revision, hardware, versions, warmup, repetitions and measured results. Keep raw machine-readable output. Label unrun experiments pending. Do not invent metrics.
- [ ] Finish with changed files, commands and outcomes, missing dependencies, remaining risks and a 60-second interview walkthrough. Draft two resume bullets grounded in verified work only.

If a dependency is unavailable, finish independent work and provide exact reproduction commands. Keep the required implementation distinct from any fallback. Leave stretch work for a later change.
