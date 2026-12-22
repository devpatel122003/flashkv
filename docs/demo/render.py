#!/usr/bin/env python3
"""Renders docs/demo/demo.txt (real output of demo.sh) to docs/demo/demo.png
as a terminal-style image. Needs Node and Playwright with Chromium.

  sh docs/demo/demo.sh > docs/demo/demo.txt 2>&1 && python3 docs/demo/render.py
"""

import html
import os
import subprocess
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
with open(os.path.join(HERE, "demo.txt")) as f:
    text = f.read()
lines = []
for line in ["$ sh docs/demo/demo.sh", *text.rstrip("\n").split("\n")]:
    cls = "c" if line.startswith("#") else "p" if line.startswith("$") else "o"
    lines.append(f'<span class="{cls}">{html.escape(line)}</span>')
page = f"""<!doctype html><meta charset=utf-8><style>
body{{margin:0;background:#11151c}}pre{{margin:0;padding:22px 26px;color:#e6e6e6;
font:14px/1.5 "DejaVu Sans Mono",monospace;width:760px}}.c{{color:#8fb8ff}}.p{{color:#f2c879}}
</style><pre>{chr(10).join(lines)}</pre>"""
with tempfile.TemporaryDirectory() as d:
    src = os.path.join(d, "demo.html")
    with open(src, "w") as f:
        f.write(page)
    js = f"""const {{ chromium }} = require('playwright');
(async () => {{ const b = await chromium.launch();
  const p = await b.newPage({{ viewport: {{ width: 812, height: 200 }}, deviceScaleFactor: 2 }});
  await p.goto('file://{src}'); const el = await p.$('pre');
  await el.screenshot({{ path: '{os.path.join(HERE, "demo.png")}' }}); await b.close(); }})();"""
    subprocess.run(["node", "-e", js], check=True, timeout=60)
print("wrote", os.path.join(HERE, "demo.png"))
