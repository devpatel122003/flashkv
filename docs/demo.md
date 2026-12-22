# 75-second demo script

A recording plan for a short screen capture. Every command and output below is
real and reproducible; record from a clean build.

## Prepare (not recorded)

```bash
cmake -S . -B build && cmake --build build -j
python3 bench/report.py
```

Open `docs/bench/index.html` in a browser and a terminal at 100 x 30
characters with a large font.

## Script

| Time | Screen | Say |
|---|---|---|
| 0:00-0:10 | Explorer, figure 1 (two bars) | "Version 1's benchmark said 16 shards were slower than 1. One run per bar, Python client." |
| 0:10-0:25 | Figure 2a | "Rerun seven times and change one thing at a time: the Python client was the ceiling. A native client does over 200k ops/s and the shard count stops mattering in memory." |
| 0:25-0:40 | Figure 3, then its table's 'log-lock waits' column | "With an fsync per write, 16 shards had the worse tail: writers queued on the one log lock while holding their shard locks. Group commit lets them share an fsync: twice the throughput with 16 shards, and no change with one, as predicted." |
| 0:40-1:10 | Terminal: `sh docs/demo/demo.sh` | "Pipelined commands, a key with a one-second TTL, a compaction, then kill -9. On restart the counter is back at 8 and the expired key is gone. The script checks both." |
| 1:10-1:15 | README limitations section | "One machine, loopback, no power-loss testing." |

## Record

Terminal only, with real output (asciinema is not installed here; `script`
from util-linux works):

```bash
script -q -c "sh docs/demo/demo.sh" docs/demo/demo.typescript
```

Regenerate the still image used in the README from fresh output:

```bash
sh docs/demo/demo.sh > docs/demo/demo.txt 2>&1 && python3 docs/demo/render.py
```

No video was recorded for this release; the README uses the still image.
