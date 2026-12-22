#!/usr/bin/env python3
"""Draws docs/release/social-preview.png (1280x640) from the sync-vs-group
run, so the numbers in the image come from bench/runs, not from hand edits."""

import os
import statistics
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "bench"))
import report  # noqa: E402

_, _, rows = report.load("e8-sync-vs-group-delay0")
med = {}
for mode in ("sync", "group"):
    for sh in (1, 16):
        med[(mode, sh)] = statistics.median(
            r["ops_sec"] for r in rows if r["mode"] == mode and r["shards"] == sh
        )
top = max(med.values())
bars = ""
for i, (mode, sh) in enumerate([("sync", 1), ("sync", 16), ("group", 1), ("group", 16)]):
    w = 620 * med[(mode, sh)] / top
    color = "#257de0" if sh == 1 else "#f47230"
    bars += (
        f'<div class="row"><span class="l">{mode}, {sh} shard{"s" if sh > 1 else ""}</span>'
        f'<span class="b" style="width:{w:.0f}px;background:{color}"></span>'
        f'<span class="v">{med[(mode, sh)] / 1000:.1f}k ops/s</span></div>'
    )
n = len(rows) // 4
page = f"""<!doctype html><meta charset=utf-8><style>
body{{margin:0;width:1280px;height:640px;background:#11151c;color:#efefef;font-family:system-ui,sans-serif}}
.w{{padding:64px 72px}}h1{{font-size:54px;margin:0 0 8px}}p{{font-size:26px;color:#b8c0cc;margin:0 0 44px}}
.row{{display:flex;align-items:center;margin:16px 0;font-size:24px}}.l{{width:230px;color:#d6d6d6}}
.b{{height:34px;border-radius:5px;display:inline-block}}.v{{margin-left:14px}}
.f{{position:absolute;bottom:40px;left:72px;font-size:20px;color:#8b95a3}}</style>
<div class=w><h1>FlashKV</h1><p>Why sixteen shards looked slower, and what group commit changed</p>
{bars}</div><div class=f>Durable writes, 50 clients, 20% INCR. Median of {n} runs per bar, one 4-CPU VM, loopback.</div>"""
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
