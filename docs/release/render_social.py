#!/usr/bin/env python3
"""Draws docs/release/social-preview.png (1280x640) from the depth-16 durable
write runs, so the numbers in the image come from bench/runs, not from hand
edits."""

import os
import statistics
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "bench"))
import report  # noqa: E402

# Durable writes at pipeline depth 16, 50 clients: the three steps.
steps = [
    ("x4-flashkv-pipe16-nobatch", "one fsync wait per request", "#8b95a3"),
    ("x4-flashkv-pipe16-batch", "batched, shard locks held", "#257de0"),
    ("x5-flashkv-pipe16", "batched, locks released", "#f47230"),
]
med, runs = {}, set()
for label, name, _ in steps:
    _, _, rows = report.load(label)
    sel = [r["ops_sec"] for r in rows if r["clients"] == 50]
    med[name] = statistics.median(sel)
    runs.add(len(sel))
assert len(runs) == 1, runs
n = runs.pop()
top = max(med.values())
bars = ""
for _, name, color in steps:
    w = 560 * med[name] / top
    bars += (
        f'<div class="row"><span class="l">{name}</span>'
        f'<span class="b" style="width:{w:.0f}px;background:{color}"></span>'
        f'<span class="v">{report.fmt(med[name])} ops/s</span></div>'
    )
gain = med[steps[-1][1]] / med[steps[0][1]]
page = f"""<!doctype html><meta charset=utf-8><style>
body{{margin:0;width:1280px;height:640px;background:#11151c;color:#efefef;font-family:system-ui,sans-serif}}
.w{{padding:64px 72px}}h1{{font-size:54px;margin:0 0 8px}}p{{font-size:26px;color:#b8c0cc;margin:0 0 44px}}
.row{{display:flex;align-items:center;margin:18px 0;font-size:24px}}.l{{width:330px;color:#d6d6d6}}
.b{{height:38px;border-radius:5px;display:inline-block}}.v{{margin-left:14px}}
.k{{font-size:26px;color:#efefef;margin-top:34px}}.k b{{color:#f47230}}
.f{{position:absolute;bottom:40px;left:72px;font-size:20px;color:#8b95a3}}</style>
<div class=w><h1>FlashKV</h1><p>C++20 key/value server: durable writes with 16 requests pipelined per connection</p>
{bars}<div class=k><b>{gain:.1f}x</b> more durable throughput, with no client ever reading data a crash could undo</div></div>
<div class=f>Group commit, 16 shards, 50 clients, 20% INCR. Median of {n} runs per bar, one 4-CPU VM, loopback.</div>"""
with tempfile.TemporaryDirectory() as d:
    src = os.path.join(d, "s.html")
    with open(src, "w") as f:
        f.write(page)
    out = os.path.join(HERE, "social-preview.png")
    js = f"""const {{ chromium }} = require('playwright');
(async () => {{ const b = await chromium.launch();
const p = await b.newPage({{ viewport: {{ width: 1280, height: 640 }} }});
await p.goto('file://{src}'); await p.screenshot({{ path: '{out}' }}); await b.close(); }})();"""
    subprocess.run(["node", "-e", js], check=True, timeout=60)
print("wrote", out)
