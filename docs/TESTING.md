# How correctness is checked

| Check | What it covers |
|---|---|
| Unit and model-based tests | Commands, expiry, eviction and batching checked against a simple reference model over random sequences (202,735 checks in the store suite) |
| Crash tests | `kill -9` during writes; an exception injected at every named compaction step; torn tails cut at every byte; bit flips; sequence gaps; full disk and failed fsync through a fault-injecting I/O layer |
| Power-loss simulation | An in-process disk that keeps only what was synced, then replays prefixes of unsynced writes and directory operations: 7,988 disks, no lost acknowledged write. It found two real recovery bugs, both fixed |
| Fuzzing | libFuzzer targets for the native decoder, the RESP decoder, command execution and recovery from damaged files; minimized corpora replay in every test run |
| Sanitizers | Every C++ suite and the server integration tests under AddressSanitizer + UndefinedBehaviorSanitizer and under ThreadSanitizer; any report fails the run |
| Integration tests | 43 tests against the real server binary over TCP, run for each connection model (threads, one event loop, several loops, unbatched) |
| Coverage | 92% of lines in the server and library |

All of these run in CI ([.github/workflows/test.yml](../.github/workflows/test.yml)).
ThreadSanitizer and the power-loss simulation each found bugs that ordinary
tests missed, including a log-rotation race that could acknowledge a write
before it was synced.

## Running the checks

```bash
ctest --test-dir build --output-on-failure
```

```bash
sh sanitize.sh
```

```bash
sh coverage.sh            # needs pip install gcovr
```

Fuzzing needs clang; see [fuzz/README.md](../fuzz/README.md).
