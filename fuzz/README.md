# Fuzzing

Four libFuzzer targets, each with a property beyond "does not crash":

| Target | Input | Checks |
|---|---|---|
| `fuzz_protocol` | raw bytes, read in chunks of 1-17 bytes | frames are 1-65536 bytes; re-encoding them gives back exactly the bytes consumed; chunk size does not change the result |
| `fuzz_resp` | raw bytes as RESP, read in chunks of 1-13 bytes | decoded commands do not depend on chunking; each translates to a reply or a native request the parser accepts; every reply is well-formed RESP |
| `fuzz_store` | newline-separated commands on a 256-byte store, optional LRU, fake clock (`TICK`) | every command gets a reply; stored key+value bytes never exceed the cap |
| `fuzz_recover` | one file of a two-generation store replaced, truncated, bit-flipped or extended | opening either succeeds or refuses; if it succeeds, opening again succeeds with identical contents |

Build and run (needs clang and its runtime, `libclang-rt-18-dev` on Ubuntu):

```bash
CXX=clang++ cmake -S . -B build-fuzz -DFLASHKV_FUZZ=ON -DFLASHKV_SANITIZE=address,undefined
cmake --build build-fuzz -j --target fuzz_protocol fuzz_resp fuzz_store fuzz_recover
mkdir -p /tmp/corpus && cp fuzz/corpus/recover/* /tmp/corpus/
./build-fuzz/fuzz_recover /tmp/corpus -max_total_time=300
```

In a normal build each target is linked with `replay_main.cpp` instead, and
ctest replays `fuzz/corpus/<target>` (`fuzz_corpus_*` tests), so inputs that
once found a bug stay as regression tests. The committed corpus is a
coverage-minimized merge (`-set_cover_merge=1`) of local runs plus the named
hand-written seeds. `FLASHKV_FUZZ_WRITE_SEEDS=<dir>` makes `fuzz_recover`
write its five starting files as seeds.

Results so far: 3 minutes each for the protocol and store targets (1.9M and
1.3M inputs) and 4 minutes for recovery with all four change types (532k
inputs) under ASan and UBSan found no failures; neither did 2.5 minutes of
`fuzz_resp` (941k inputs) after RESP support was added. CI runs each target for
60 seconds.
