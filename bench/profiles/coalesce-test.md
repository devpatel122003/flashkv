# One send per reply instead of two (informal, not adopted)

Thread-per-connection writes each reply as two `send()` calls (4-byte length,
then body) with `TCP_NODELAY`, kept from version 1. Test: the same server with
the length prepended to the body and one `send()`:

```diff
-    if (!transfer(client, &len, 4, true) ||
-        !transfer(client, result.data(), result.size(), true))
+    result.insert(0, (const char *)&len, 4);
+    if (!transfer(client, result.data(), result.size(), true))
```

Both RelWithDebInfo, `--shards 16`, memory mode, `loadgen --clients 10
--ops 300000 --mixed`, after a preload, alternating. ops/s and p99 µs:

| Pair | Two sends | One send |
|---|---|---|
| 1 | 456,380 / 67.5 | 430,647 / 60.5 |
| 2 | 383,300 / 68.0 | 446,119 / 69.9 |
| 3 | 505,654 / 54.0 | 352,530 / 58.0 |

No difference that stands out from run-to-run noise on loopback, so the
version 1 I/O pattern stays. Three pairs is a small sample; this was a quick
check, not a run directory.
