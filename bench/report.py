#!/usr/bin/env python3
"""Builds the benchmark explorer and README/BENCHMARKS tables from raw runs.

  python3 bench/report.py            # writes docs/bench/index.html,
                                     # docs/bench/results.csv and the generated
                                     # section of BENCHMARKS.md

Every number shown comes from bench/runs/*/results.jsonl (or the version 1
file bench/v1/results.jsonl). Nothing is typed in by hand. A figure whose
runs are missing is skipped and listed as missing.
"""

import csv
import glob
import itertools
import html
import json
import re
import os
import statistics
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
RUNS = os.path.join(ROOT, "bench", "runs")
OUT = os.path.join(ROOT, "docs", "bench")
COLORS = ["var(--s1)", "var(--s2)", "var(--s3)", "var(--s4)"]


def load(label):
    """Newest run directory whose name ends with -<label>."""
    dirs = sorted(d for d in glob.glob(os.path.join(RUNS, f"*-{label}")) if os.path.isdir(d))
    if not dirs:
        return None, None, []
    d = dirs[-1]
    with open(os.path.join(d, "meta.json")) as f:
        meta = json.load(f)
    with open(os.path.join(d, "results.jsonl")) as f:
        rows = [json.loads(x) for x in f if x.strip()]
    return os.path.relpath(d, ROOT), meta, rows


def summary(values):
    v = sorted(values)
    return {"n": len(v), "med": statistics.median(v), "min": v[0], "max": v[-1]} if v else None


def group(rows, key, field):
    out = {}
    for r in rows:
        if "error" in r:
            continue
        out.setdefault(key(r), []).append(r[field])
    return {k: summary(v) for k, v in out.items()}


def fmt(x, unit=""):
    if x >= 100000:
        s = f"{x / 1000:,.0f}k"
    elif x >= 10000:
        s = f"{x / 1000:,.1f}k"
    elif x >= 100:
        s = f"{x:,.0f}"
    else:
        s = f"{x:,.3g}"
    return s + unit


# Unique, stable ids for chart titles (several charts share a title).
CHART_IDS = itertools.count(1)


# ---- SVG helpers ---------------------------------------------------------------
def esc(s):
    return html.escape(str(s), quote=True)


def hbars(title, groups, series, data, unit, note=""):
    """Horizontal grouped bars. data[(group, series)] = summary dict.
    Bars show the median; the thin line spans min to max across repeats."""
    label_w, bar_h, gap, pad = 190, 18, 2, 14
    width = 720
    plot_w = width - label_w - 90
    vmax = max((s["max"] for s in data.values() if s), default=1) or 1
    rows_h = len(groups) * (len(series) * (bar_h + gap) + pad)
    height = rows_h + 40
    tid = f"t{next(CHART_IDS)}"
    out = [
        f'<svg viewBox="0 0 {width} {height}" role="img" aria-labelledby="{tid}" '
        f'class="chart"><title id="{tid}">{esc(title)}</title>'
    ]
    y = 8
    for g in groups:
        out.append(
            f'<text x="{label_w - 10}" y="{y + len(series) * (bar_h + gap) / 2 + 4}" '
            f'text-anchor="end" class="lbl">{esc(g)}</text>'
        )
        for i, sname in enumerate(series):
            s = data.get((g, sname))
            if s:
                w = max(2, plot_w * s["med"] / vmax)
                x0, x1 = plot_w * s["min"] / vmax, plot_w * s["max"] / vmax
                tip = (
                    f"{g}, {sname}: median {fmt(s['med'], unit)} "
                    f"(min {fmt(s['min'], unit)}, max {fmt(s['max'], unit)}, n={s['n']})"
                )
                out.append(
                    f"<g><title>{esc(tip)}</title>"
                    f'<rect x="{label_w}" y="{y}" width="{w:.1f}" height="{bar_h}" rx="4" '
                    f'fill="{COLORS[i % 4]}"/>'
                    f'<line x1="{label_w + x0:.1f}" x2="{label_w + x1:.1f}" y1="{y + bar_h / 2}" '
                    f'y2="{y + bar_h / 2}" class="whisker"/>'
                    f'<text x="{label_w + max(w, x1) + 6:.1f}" y="{y + 13}" class="val">'
                    f"{esc(fmt(s['med'], unit))}</text></g>"
                )
            y += bar_h + gap
        y += pad
    out.append(f'<line x1="{label_w}" x2="{label_w}" y1="0" y2="{rows_h}" class="axis"/>')
    out.append(
        f'<text x="{label_w}" y="{height - 8}" class="note">{esc(note or "Bar: median. Line: min to max across repeats.")}</text>'
    )
    out.append("</svg>")
    legend = "".join(
        f'<span class="key"><i style="background:{COLORS[i % 4]}"></i>{esc(s)}</span>'
        for i, s in enumerate(series)
    )
    return f'<p class="sub">{esc(title)}</p><div class="legend">{legend}</div>' + "".join(out)


def tip(sname, x, s, unit):
    return (
        f"{sname}, {x}: median {fmt(s['med'], unit)} "
        f"(min {fmt(s['min'], unit)}, max {fmt(s['max'], unit)}, n={s['n']})"
    )


def table(headers, rows, caption):
    head = "".join(f"<th scope=col>{esc(h)}</th>" for h in headers)
    body = "".join(
        "<tr>"
        + "".join(
            f"<th scope=row>{esc(c)}</th>" if i == 0 else f"<td>{esc(c)}</td>"
            for i, c in enumerate(r)
        )
        + "</tr>"
        for r in rows
    )
    return (
        f'<div class="tablewrap"><table><caption>{esc(caption)}</caption>'
        f"<thead><tr>{head}</tr></thead><tbody>{body}</tbody></table></div>"
    )


def lines(title, xs, series, data, unit, xlabel, ylabel):
    """data[(series, x)] = summary. Categorical x positions."""
    width, height, left, bottom = 720, 300, 70, 40
    pw, ph = width - left - 120, height - bottom - 20
    vmax = max((s["max"] for s in data.values() if s), default=1) or 1
    tid = f"t{next(CHART_IDS)}"
    out = [
        f'<svg viewBox="0 0 {width} {height}" role="img" aria-labelledby="{tid}" class="chart">'
        f'<title id="{tid}">{esc(title)}</title>'
    ]
    for k in range(5):
        v = vmax * k / 4
        y = 20 + ph - ph * k / 4
        out.append(
            f'<line x1="{left}" x2="{left + pw}" y1="{y}" y2="{y}" class="grid"/>'
            f'<text x="{left - 6}" y="{y + 4}" text-anchor="end" class="tick">{esc(fmt(v))}</text>'
        )
    xpos = {x: left + pw * (i + 0.5) / len(xs) for i, x in enumerate(xs)}
    for x in xs:
        out.append(
            f'<text x="{xpos[x]}" y="{20 + ph + 18}" text-anchor="middle" class="tick">{esc(x)}</text>'
        )
    for i, sname in enumerate(series):
        pts = [
            (xpos[x], 20 + ph - ph * data[(sname, x)]["med"] / vmax, x, data[(sname, x)])
            for x in xs
            if data.get((sname, x))
        ]
        if not pts:
            continue
        out.append(
            f'<polyline fill="none" stroke="{COLORS[i % 4]}" stroke-width="2" points="'
            + " ".join(f"{px:.1f},{py:.1f}" for px, py, _, _ in pts)
            + '"/>'
        )
        for px, py, x, s in pts:
            out.append(
                f"<g><title>{esc(tip(sname, x, s, unit))}</title>"
                f'<circle cx="{px:.1f}" cy="{py:.1f}" r="5" fill="{COLORS[i % 4]}" class="dot"/>'
                f'<circle cx="{px:.1f}" cy="{py:.1f}" r="12" fill="transparent"/></g>'
            )
        lx, ly = pts[-1][0], pts[-1][1]
        out.append(f'<text x="{lx + 10}" y="{ly + 4 + i * 12}" class="val">{esc(sname)}</text>')
    out.append(
        f'<text x="{left + pw / 2}" y="{height - 4}" text-anchor="middle" class="note">{esc(xlabel)}</text>'
    )
    out.append(
        f'<text x="14" y="{20 + ph / 2}" transform="rotate(-90 14 {20 + ph / 2})" text-anchor="middle" class="note">{esc(ylabel)}</text>'
    )
    out.append("</svg>")
    legend = "".join(
        f'<span class="key"><i style="background:{COLORS[i % 4]}"></i>{esc(s)}</span>'
        for i, s in enumerate(series)
    )
    return f'<p class="sub">{esc(title)}</p><div class="legend">{legend}</div>' + "".join(out)


# ---- Figures ---------------------------------------------------------------------
def cell_name(r):
    return (
        f"{r['clients']} clients, {'hot' if r['hot'] else 'uniform'}, "
        f"{'20% INCR' if r['mixed'] else 'reads'}, {r.get('mode', 'sync' if r.get('sync') else 'memory')}"
    )


def figures():
    figs, missing, sources = [], [], []

    # 1. The original observation (version 1, one pass, Python client, -O0).
    v1 = os.path.join(ROOT, "bench", "v1", "results.jsonl")
    if os.path.exists(v1):
        with open(v1) as f:
            rows = [json.loads(x) for x in f]
        sel = [r for r in rows if r["clients"] == 50 and not r["hot"] and r["mixed"]]
        data = {
            (
                ("sync" if r["sync"] else "memory"),
                f"{r['shards']} shard" + ("s" if r["shards"] > 1 else ""),
            ): summary([r["ops_sec"]])
            for r in sel
        }
        groups = ["memory", "sync"]
        series = ["1 shard", "16 shards"]
        figs.append(
            (
                "observed",
                "1. The observation: 16 shards looked slower",
                "Version 1, one pass per cell, Python client, default (-O0) build, "
                "50 clients, uniform keys, 20% INCR. Measured on the original host "
                "(AMD EPYC 9V74, 2-CPU quota), not this one.",
                hbars(
                    "Version 1 single-pass throughput",
                    groups,
                    series,
                    data,
                    " ops/s",
                    "One sample per bar (no repeats).",
                ),
                table(
                    ["Mode", "Shards", "ops/s", "p99 ms"],
                    [
                        [
                            ("sync" if r["sync"] else "memory"),
                            r["shards"],
                            f"{r['ops_sec']:.0f}",
                            f"{r['p99_ms']:.1f}",
                        ]
                        for r in sel
                    ],
                    "Version 1 raw values",
                ),
                "bench/v1/results.jsonl",
            )
        )
    else:
        missing.append("bench/v1/results.jsonl")

    # 2. Reproduction ladder.
    ladder = [
        ("e1-v1-O0-python", "v1 -O0, Python client"),
        ("e2-v1-O2-python", "v1 -O2, Python client"),
        ("e5-v1-O0-python-2cpu", "v1 -O0, Python client, 2 CPUs"),
        ("e3-v1-O0-native", "v1 -O0, native client"),
        ("e4-v1-O2-native", "v1 -O2, native client"),
        ("e6-v1-O2-native-2cpu", "v1 -O2, native client, 2 CPUs"),
    ]
    for mode in ("memory", "sync"):
        data, trows, groups, used = {}, [], [], []
        for label, name in ladder:
            d, meta, rows = load(label)
            if not rows:
                missing.append(label)
                continue
            used.append(d)
            groups.append(name)
            g = group([r for r in rows if r["mode"] == mode], lambda r: r["shards"], "ops_sec")
            p = group([r for r in rows if r["mode"] == mode], lambda r: r["shards"], "p99_us")
            for sh, s in g.items():
                data[(name, f"{sh} shard" + ("s" if sh > 1 else ""))] = s
                trows.append(
                    [
                        name,
                        sh,
                        s["n"],
                        fmt(s["med"]),
                        f"{fmt(s['min'])} to {fmt(s['max'])}",
                        f"{p[sh]['med'] / 1000:.2f}",
                    ]
                )
        if groups:
            figs.append(
                (
                    f"ladder-{mode}",
                    f"2{'a' if mode == 'memory' else 'b'}. Changing one factor at a time ({mode} mode)",
                    "Version 1 server, 50 clients, uniform keys, 20% INCR, 10,000 ops per run, "
                    "7 repeats in alternating order. Native client = bench loadgen.",
                    hbars(
                        f"Reproduction ladder, {mode}",
                        groups,
                        ["1 shard", "16 shards"],
                        data,
                        " ops/s",
                    ),
                    table(
                        ["Setup", "Shards", "Runs", "Median ops/s", "Range", "Median p99 ms"],
                        trows,
                        f"Reproduction ladder, {mode} mode",
                    ),
                    ", ".join(used),
                )
            )
            sources += used

    # 3. Convoy and group commit.
    for label, title in (
        ("e8-sync-vs-group-delay0", "this disk (fdatasync median ~50 us)"),
        ("e8-sync-vs-group-delay1000", "emulated slow disk (+1 ms per fdatasync)"),
        ("x5-sync-vs-group-delay0", "this disk, after writers stopped holding shard locks"),
        ("x5-sync-vs-group-delay1000", "slow disk, after writers stopped holding shard locks"),
    ):
        d, meta, rows = load(label)
        if not rows:
            missing.append(label)
            continue
        key = lambda r: (r["mode"], r["shards"])  # noqa: E731
        g, p = group(rows, key, "ops_sec"), group(rows, key, "p99_us")
        per = {}
        for r in rows:
            s = r["stats"]
            per.setdefault(key(r), []).append(
                (
                    int(s["synced_records"]) / max(1, int(s["syncs"])),
                    int(s["log_contended"]) / max(1, int(s["synced_records"])),
                )
            )
        data = {(m, f"{sh} shard" + ("s" if sh > 1 else "")): g[(m, sh)] for m, sh in g}
        pdata = {
            (m, f"{sh} shard" + ("s" if sh > 1 else "")): {
                k: v / 1000 for k, v in p[(m, sh)].items() if k != "n"
            }
            | {"n": p[(m, sh)]["n"]}
            for m, sh in p
        }
        trows = [
            [
                m,
                sh,
                g[(m, sh)]["n"],
                fmt(g[(m, sh)]["med"]),
                f"{fmt(g[(m, sh)]['min'])} to {fmt(g[(m, sh)]['max'])}",
                f"{p[(m, sh)]['med'] / 1000:.1f}",
                f"{statistics.median(x[0] for x in per[(m, sh)]):.2f}",
                f"{statistics.median(x[1] for x in per[(m, sh)]):.2f}",
            ]
            for m, sh in sorted(g)
        ]
        figs.append(
            (
                label,
                f"3. Sync logging vs group commit, {title}",
                "Current server, 50 clients, uniform keys, 20% INCR, 20,000 ops, 5 repeats in "
                "alternating order. 'Waits per write' counts writes that found the log lock taken.",
                hbars("Throughput", ["sync", "group"], ["1 shard", "16 shards"], data, " ops/s")
                + hbars(
                    "p99 latency",
                    ["sync", "group"],
                    ["1 shard", "16 shards"],
                    pdata,
                    " ms",
                    "p99 in milliseconds. Bar: median. Line: min to max.",
                ),
                table(
                    [
                        "Mode",
                        "Shards",
                        "Runs",
                        "Median ops/s",
                        "Range",
                        "Median p99 ms",
                        "Records per fsync",
                        "Log-lock waits per write",
                    ],
                    trows,
                    "Sync vs group",
                ),
                d,
            )
        )

    # 4. Throughput vs concurrency (48-cell grid).
    for label, ops in (("lab48-10k-native", "10,000"), ("lab48-1M-native", "1,000,000")):
        d, meta, rows = load(label)
        if not rows:
            missing.append(label)
            continue
        if label == "lab48-1M-native":
            rows = [r for r in rows if r.get("repeat") == 0]  # see the run's NOTE.md
        sel = [r for r in rows if not r["hot"] and r["mixed"]]
        series = ["memory, 1 shard", "memory, 16 shards", "sync, 1 shard", "sync, 16 shards"]
        g = group(
            sel,
            lambda r: (
                f"{r['mode']}, {r['shards']} shard" + ("s" if r["shards"] > 1 else ""),
                f"{r['clients']} clients",
            ),
            "ops_sec",
        )
        xs = ["1 clients", "10 clients", "50 clients"]
        allg = group(rows, lambda r: (cell_name(r), r["shards"]), "ops_sec")
        allp = group(rows, lambda r: (cell_name(r), r["shards"]), "p99_us")
        cells = sorted({c for c, _ in allg})
        trows = []
        for c in cells:
            a, b = allg.get((c, 1)), allg.get((c, 16))
            pa, pb = allp.get((c, 1)), allp.get((c, 16))
            if a and b:
                overlap = "yes" if a["min"] <= b["max"] and b["min"] <= a["max"] else "no"
                trows.append(
                    [
                        c,
                        a["n"],
                        fmt(a["med"]),
                        fmt(b["med"]),
                        f"{b['med'] / a['med']:.2f}",
                        overlap,
                        f"{pa['med']:.0f}",
                        f"{pb['med']:.0f}",
                    ]
                )
        figs.append(
            (
                label,
                f"4. All 48 cells, {ops} ops per run",
                "Native client, current server, uniform keys with 20% INCR shown in the chart; "
                "every cell in the table. "
                + (
                    "One run per cell (stopped after repeat 0, see the run's NOTE.md)."
                    if label == "lab48-1M-native"
                    else f"{meta.get('repeats')} repeats per cell."
                ),
                lines(
                    "Throughput vs clients",
                    xs,
                    series,
                    g,
                    " ops/s",
                    "concurrent clients",
                    "median ops/s",
                ),
                table(
                    [
                        "Cell",
                        "Runs",
                        "1 shard ops/s",
                        "16 shards ops/s",
                        "16/1",
                        "Ranges overlap",
                        "1 shard p99 us",
                        "16 shards p99 us",
                    ],
                    trows,
                    f"48-cell grid, {ops} ops",
                ),
                d,
            )
        )

    # 5. Event loop and pipelining.
    variants = [
        ("x1-threads-pipe1", "threads, depth 1"),
        ("x1-threads-pipe16", "threads, depth 16"),
        ("x1-eventloop-pipe1", "event loop v1, depth 1"),
        ("x2-eventloop-fixed-pipe1", "event loop v2, depth 1"),
        ("x1-eventloop-pipe16", "event loop v1, depth 16"),
        ("x2-eventloop-fixed-pipe16", "event loop v2, depth 16"),
    ]
    data, trows, groups, used = {}, [], [], []
    for label, name in variants:
        d, meta, rows = load(label)
        if not rows:
            missing.append(label)
            continue
        used.append(d)
        groups.append(name)
        g = group(rows, lambda r: r["clients"], "ops_sec")
        c = group(rows, lambda r: r["clients"], "server_cpu_s")
        for cl, s in g.items():
            data[(name, f"{cl} clients")] = s
            trows.append(
                [
                    name,
                    cl,
                    s["n"],
                    fmt(s["med"]),
                    f"{c[cl]['med']:.2f}",
                    f"{c[cl]['med'] / 500000 * 1e6:.1f}",
                ]
            )
    if groups:
        figs.append(
            (
                "eventloop",
                "5. Thread per connection vs epoll prototype, by pipeline depth",
                "Memory mode, 16 shards, uniform keys, 20% INCR, 500,000 ops, 5 repeats. "
                "v2 removed a per-iteration idle sweep and redundant epoll_ctl calls; it did not help.",
                hbars(
                    "Pipelining and event loop",
                    groups,
                    ["10 clients", "50 clients"],
                    data,
                    " ops/s",
                ),
                table(
                    [
                        "Server, pipeline depth",
                        "Clients",
                        "Runs",
                        "Median ops/s",
                        "Server CPU s",
                        "Server CPU us/op",
                    ],
                    trows,
                    "Event loop and pipelining",
                ),
                ", ".join(used),
            )
        )

    # 6. Redis.
    data, trows, used = {}, [], []
    for label, target in (
        ("x9-redis-d1", "Redis"),
        ("x9-flashkv-d1", "FlashKV"),
        ("x9-redis-d16", "Redis"),
        ("x9-flashkv-d16", "FlashKV"),
    ):
        d, meta, rows = load(label)
        if not rows:
            missing.append(label)
            continue
        used.append(d)
        depth = 1 if label.endswith("d1") else 16
        g = group(rows, lambda r: (r["mode"], r["clients"]), "ops_sec")
        for (mode, cl), s in g.items():
            if cl != 50:
                continue
            name = {
                "memory": "no persistence",
                "sync": "fsync per write" if target == "FlashKV" else "appendfsync always",
                "group": "group commit",
            }[mode]
            grp = f"depth {depth}, {'no persistence' if mode == 'memory' else 'ack after fsync'}"
            key = f"{target} ({name})"
            data[(grp, key)] = s
            trows.append([grp, key, s["n"], fmt(s["med"]), f"{fmt(s['min'])} to {fmt(s['max'])}"])
    if used:
        rv = load("x9-redis-d1")[1] or {}
        series = [
            "Redis (no persistence)",
            "FlashKV (no persistence)",
            "Redis (appendfsync always)",
            "FlashKV (group commit)",
        ]
        groups = [
            "depth 1, no persistence",
            "depth 1, ack after fsync",
            "depth 16, no persistence",
            "depth 16, ack after fsync",
        ]
        figs.append(
            (
                "redis",
                "6. Redis through the same load generator (50 clients)",
                f"{rv.get('redis_version', 'redis-server')}. Same client, keys, 20% INCR, "
                "concurrency and pipeline depth; 200,000 ops, 5 repeats. Each server pinned to "
                "CPUs 0-1 and the load generator to CPUs 2-3. Redis serves commands on one main "
                "thread; FlashKV uses 16 shards and a thread per connection, so it can use both "
                "CPUs. Redis is driven over RESP and FlashKV over its native framing. 'Ack after "
                "fsync' compares Redis appendfsync always with FlashKV group commit; both reply "
                "only after an fsync covers the write.",
                hbars("Redis comparison", groups, series, data, " ops/s"),
                table(
                    ["Setup", "Server", "Runs", "Median ops/s", "Range"], trows, "Redis comparison"
                ),
                ", ".join(used),
            )
        )

    # 7. Recovery and memory per key.
    d, meta, rows = load("recovery")
    if rows:
        keys = sorted({r["keys"] for r in rows})
        gl = group(rows, lambda r: r["keys"], "recovery_log_s")
        gs = group(rows, lambda r: r["keys"], "recovery_snapshot_s")
        gb = group(rows, lambda r: r["keys"], "bytes_per_key")
        data = {}
        for k in keys:
            data[(f"{k:,} keys", "replay whole log")] = gl[k]
            data[(f"{k:,} keys", "load snapshot")] = gs[k]
        trows = [
            [
                f"{k:,}",
                gl[k]["n"],
                f"{gl[k]['med']:.3f}",
                f"{gs[k]['med']:.3f}",
                f"{gb[k]['med']:.0f}",
                f"{statistics.median(r['log_bytes'] for r in rows if r['keys'] == k) / 1e6:.1f}",
            ]
            for k in keys
        ]
        figs.append(
            (
                "recovery",
                "7. Recovery time and memory per key",
                "16 shards, 16-byte values, keys 'key:N'. Time from process start until the port "
                "accepts, after SIGKILL. Memory per key = (RSS after load - RSS empty) / keys.",
                hbars(
                    "Recovery time",
                    [f"{k:,} keys" for k in keys],
                    ["replay whole log", "load snapshot"],
                    data,
                    " s",
                ),
                table(
                    [
                        "Keys",
                        "Runs",
                        "Log replay s",
                        "Snapshot load s",
                        "RSS bytes per key",
                        "Log MB",
                    ],
                    trows,
                    "Recovery",
                ),
                d,
            )
        )
    else:
        missing.append("recovery")

    # 8. Eviction.
    d, meta, rows = load("evict")
    if rows:
        g = group(rows, lambda r: (r["pattern"], r["policy"]), "hit_rate")
        o = group(rows, lambda r: (r["pattern"], r["policy"]), "ops_sec")
        names = {"hot90": "fixed hot 10%", "shifting": "hot 10% moves", "zipf": "Zipf 0.99"}
        data = {
            (names[pt], pol): {k: (v * 100 if k != "n" else v) for k, v in s.items()}
            for (pt, pol), s in g.items()
        }
        trows = [
            [names[pt], pol, s["n"], f"{s['med']:.3f}", f"{fmt(o[(pt, pol)]['med'])}"]
            for (pt, pol), s in sorted(g.items())
        ]
        figs.append(
            (
                "evict",
                "8. Memory policy on cache-style workloads",
                "In process, 16 shards, cap = 20% of 10,000 keys, GET then SET on miss, "
                "1,000,000 measured accesses after 100,000 warmup, 5 seeds.",
                hbars("Hit rate", list(names.values()), ["reject", "lru", "lfu"], data, "%"),
                table(
                    ["Pattern", "Policy", "Seeds", "Median hit rate", "Median ops/s"],
                    trows,
                    "Eviction",
                ),
                d,
            )
        )
    else:
        missing.append("evict")

    # 9. The store alone: threads calling Store::run directly, no sockets.
    d, meta, rows = load("inproc")
    if rows:

        def wl(r):
            return ("90% one key" if r["hot"] else "uniform keys") + (
                ", 20% INCR" if r["mixed"] else ", reads"
            )

        names = [
            "uniform keys, reads",
            "uniform keys, 20% INCR",
            "90% one key, reads",
            "90% one key, 20% INCR",
        ]
        g = group(rows, lambda r: (r["threads"], wl(r), r["shards"]), "ops_sec")
        w = group(rows, lambda r: (r["threads"], wl(r), r["shards"]), "shard_wait_ms")
        data = {
            (n, f"{sh} shard" + ("s" if sh > 1 else "")): g[(4, n, sh)]
            for n in names
            for sh in (1, 16)
            if (4, n, sh) in g
        }
        trows = [
            [
                t,
                n,
                sh,
                s["n"],
                fmt(s["med"]),
                f"{fmt(s['min'])} to {fmt(s['max'])}",
                f"{w[(t, n, sh)]['med']:.0f}",
            ]
            for (t, n, sh), s in sorted(
                g.items(), key=lambda kv: (kv[0][0], names.index(kv[0][1]), kv[0][2])
            )
        ]
        figs.append(
            (
                "inproc",
                "9. The store alone, without the network",
                f"{meta.get('cpus_online', '?')} CPUs. Threads call Store::run directly in one "
                "process, memory mode, 100 preloaded keys, requests built before timing, "
                f"{min(r['ops'] for r in rows):,} operations per thread. The chart shows 4 threads; the table "
                "has 1, 4 and 16. With more than one thread and no network in the way, 16 shards "
                "beat 1 shard on every workload, most on uniform keys.",
                hbars(
                    "In-process throughput, 4 threads",
                    names,
                    ["1 shard", "16 shards"],
                    data,
                    " ops/s",
                ),
                table(
                    [
                        "Threads",
                        "Workload",
                        "Shards",
                        "Runs",
                        "Median ops/s",
                        "Range",
                        "Median lock wait ms",
                    ],
                    trows,
                    "In-process store",
                ),
                d,
            )
        )
    else:
        missing.append("inproc")

    # 10. Durable pipelined writes: batching, then lock-free waits.
    variants = [
        ("x4-flashkv-pipe16-nobatch", "one fsync wait per request"),
        ("x4-flashkv-pipe16-batch", "batched, shard locks held"),
        ("x5-flashkv-pipe16", "batched, shard locks released"),
        ("x4-redis-pipe16", "Redis appendfsync always"),
    ]
    data, trows, used, names = {}, [], [], []
    for label, name in variants:
        d, meta, rows = load(label)
        if not rows:
            missing.append(label)
            continue
        used.append(d)
        names.append(name)
        g = group(rows, lambda r: r["clients"], "ops_sec")
        p = group(rows, lambda r: r["clients"], "p99_us")
        for cl, st in sorted(g.items()):
            data[(f"{cl} clients", name)] = st
            sy = [
                int(r["stats"]["synced_records"]) / max(1, int(r["stats"]["syncs"]))
                for r in rows
                if r["clients"] == cl and r.get("stats", {}).get("syncs")
            ]
            trows.append(
                [
                    name,
                    cl,
                    st["n"],
                    fmt(st["med"]),
                    f"{fmt(st['min'])} to {fmt(st['max'])}",
                    f"{p[cl]['med'] / 1000:.2f}",
                    f"{statistics.median(sy):.1f}" if sy else "-",
                ]
            )
    if names:
        figs.append(
            (
                "pipeline",
                "10. Durable writes at pipeline depth 16",
                "Group commit, 16 shards, uniform keys, 20% INCR, 200,000 ops, 5 repeats, "
                "unpinned. First each pipelined write waited for its own fsync; then a "
                "connection's pipelined requests were run as one batch with one wait; then "
                "writers stopped holding shard locks during that wait and readers wait for the "
                "log record they observed instead.",
                hbars(
                    "Depth 16, ack after fsync",
                    ["10 clients", "50 clients"],
                    names,
                    data,
                    " ops/s",
                ),
                table(
                    [
                        "Server",
                        "Clients",
                        "Runs",
                        "Median ops/s",
                        "Range",
                        "Median p99 ms",
                        "Records per fsync",
                    ],
                    trows,
                    "Durable pipelined writes",
                ),
                ", ".join(used),
            )
        )

    # 11. Several event loops.
    variants = [
        ("x7-loops-threads", "thread per connection"),
        ("x7-loops-1", "1 event loop"),
        ("x7-loops-2-epollexclusive", "2 loops, shared socket (EPOLLEXCLUSIVE)"),
        ("x7-loops-2-reuseport", "2 loops, SO_REUSEPORT"),
        ("x7-loops-4-reuseport", "4 loops, SO_REUSEPORT"),
    ]
    data, trows, used, names = {}, [], [], []
    for label, name in variants:
        d, meta, rows = load(label)
        if not rows:
            missing.append(label)
            continue
        used.append(d)
        names.append(name)
        g = group(rows, lambda r: r["clients"], "ops_sec")
        p = group(rows, lambda r: r["clients"], "p99_us")
        for cl, st in sorted(g.items()):
            data[(name, f"{cl} clients")] = st
            trows.append(
                [
                    name,
                    cl,
                    st["n"],
                    fmt(st["med"]),
                    f"{fmt(st['min'])} to {fmt(st['max'])}",
                    f"{p[cl]['med'] / 1000:.2f}",
                ]
            )
    if names:
        figs.append(
            (
                "loops",
                "11. One event loop, several, or a thread per connection",
                "Memory mode, 16 shards, depth 1, uniform keys, 20% INCR, 200,000 ops, 5 repeats. "
                "Server pinned to CPUs 0-1, load generator to 2-3. The shared-socket version was "
                "a first attempt: per-thread CPU times showed one loop serving every connection.",
                hbars("Event loops", names, ["10 clients", "50 clients"], data, " ops/s"),
                table(
                    ["Server", "Clients", "Runs", "Median ops/s", "Range", "Median p99 ms"],
                    trows,
                    "Event loops",
                ),
                ", ".join(used),
            )
        )

    # 12. How long a group-commit leader waits for company.
    data, trows, used = {}, [], []
    for delay, disk in ((0, "this disk"), (1000, "+1 ms per fdatasync")):
        for wait in (0, 100, 500):
            label = f"x8-groupwait-d{delay}-w{wait}"
            d, meta, rows = load(label)
            if not rows:
                missing.append(label)
                continue
            used.append(d)
            g = summary([r["ops_sec"] for r in rows])
            data[(disk, f"wait {wait} us")] = g
            rec = statistics.median(
                int(r["stats"]["synced_records"]) / max(1, int(r["stats"]["syncs"])) for r in rows
            )
            p99 = statistics.median(r["p99_us"] for r in rows) / 1000
            trows.append(
                [
                    disk,
                    wait,
                    g["n"],
                    fmt(g["med"]),
                    f"{fmt(g['min'])} to {fmt(g['max'])}",
                    f"{p99:.2f}",
                    f"{rec:.1f}",
                ]
            )
    if used:
        figs.append(
            (
                "groupwait",
                "12. Group commit: waiting for more writers before the fsync",
                "--group-wait-us lets the leader wait for more records before it syncs. Group "
                "mode, 16 shards, 50 clients, depth 1, 100,000 ops, 7 repeats, server pinned to "
                "CPUs 0-1 and load generator to 2-3.",
                hbars(
                    "Group wait",
                    ["this disk", "+1 ms per fdatasync"],
                    ["wait 0 us", "wait 100 us", "wait 500 us"],
                    data,
                    " ops/s",
                ),
                table(
                    [
                        "Disk",
                        "Wait us",
                        "Runs",
                        "Median ops/s",
                        "Range",
                        "Median p99 ms",
                        "Records per fsync",
                    ],
                    trows,
                    "Group wait",
                ),
                ", ".join(used),
            )
        )

    # 13. Memory per key before and after packing the entry.
    data, trows, used = {}, [], []
    for label, name in (
        ("x6-memory-before", "64-bit LRU clock"),
        ("x6-memory-after", "32-bit LRU clock"),
    ):
        d, meta, rows = load(label)
        if not rows:
            missing.append(label)
            continue
        used.append(d)
        gb = group(rows, lambda r: r["keys"], "bytes_per_key")
        for k, st in sorted(gb.items()):
            data[(f"{k:,} keys", name)] = st
            trows.append([name, f"{k:,}", st["n"], f"{st['med']:.1f}"])
    if used:
        figs.append(
            (
                "memory",
                "13. Memory per key with the per-entry log position",
                "Each entry now records the log position of its last write so readers can wait "
                "for exactly that record. With a 64-bit LRU clock the hash-map node needed 112 "
                "bytes (malloc's 128-byte class); a 32-bit clock brings it to 104 (the 112 "
                "class). 16 shards, 16-byte values, (RSS after load - RSS empty) / keys, "
                "3 repeats.",
                hbars(
                    "Memory per key",
                    sorted({g for g, _ in data}, key=lambda x: int(x.split()[0].replace(",", ""))),
                    ["64-bit LRU clock", "32-bit LRU clock"],
                    data,
                    " B",
                ),
                table(["Entry", "Keys", "Runs", "Median bytes per key"], trows, "Memory per key"),
                ", ".join(used),
            )
        )
    return figs, missing


CSS = """
:root{color-scheme:light;--bg:#fff;--fg:#191919;--muted:#595959;--line:#d0d0d0;--s1:#257de0;--s2:#f47230;--s3:#00b894;--s4:#f2a600;--focus:#6a4ce2}
@media (prefers-color-scheme:dark){:root{color-scheme:dark;--bg:#191919;--fg:#efefef;--muted:#b0b0b0;--line:#444;--s1:#338ced;--s2:#e76624;--s3:#00a888;--s4:#d28e05;--focus:#9887ef}}
*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--fg);font:16px/1.55 system-ui,-apple-system,Segoe UI,sans-serif}
main{max-width:860px;margin:0 auto;padding:24px 18px 64px}h1{font-size:1.7rem;line-height:1.2}h2{font-size:1.2rem;margin-top:2.4rem}
a{color:inherit}a:focus-visible,summary:focus-visible{outline:3px solid var(--focus);outline-offset:2px}
.skip{position:absolute;left:-999px}.skip:focus{left:12px;top:12px;background:var(--bg);padding:6px}
.meta,.note,.cap{color:var(--muted)}.cap{font-size:.95rem}
.chart{width:100%;height:auto;display:block;margin:6px 0}.lbl,.val,.tick{fill:var(--fg);font-size:12px}.note{fill:var(--muted);font-size:11px}
.axis,.grid{stroke:var(--line)}.whisker{stroke:var(--fg);stroke-width:1.5}.dot{stroke:var(--bg);stroke-width:2}
.legend{display:flex;flex-wrap:wrap;gap:14px;font-size:.9rem;margin-top:8px}.key i{display:inline-block;width:12px;height:12px;border-radius:3px;margin-right:6px;vertical-align:-1px}
.tablewrap{overflow-x:auto}table{border-collapse:collapse;font-size:.85rem;margin:8px 0;min-width:100%}caption{text-align:left;color:var(--muted);padding:4px 0}
th,td{border-bottom:1px solid var(--line);padding:4px 8px;text-align:right;white-space:nowrap}th[scope=row],thead th:first-child{text-align:left}
.sub{font-weight:600;margin:14px 0 0}details{margin:6px 0}code{font-size:.9em}nav ol{padding-left:1.2rem}
@media (prefers-reduced-motion:reduce){*{animation:none!important;transition:none!important}}
"""


def page(figs, missing, meta):
    nav = "".join(f'<li><a href="#{fid}">{esc(t)}</a></li>' for fid, t, *_ in figs)
    body = []
    for fid, title, cap, chart, tbl, src in figs:
        links = " ".join(
            f'<a href="../../{esc(s.strip())}/results.jsonl">{esc(s.strip())}</a>'
            if not s.strip().endswith(".jsonl")
            else f'<a href="../../{esc(s.strip())}">{esc(s.strip())}</a>'
            for s in src.split(",")
        )
        body.append(
            f'<section id="{fid}" aria-labelledby="{fid}-h"><h2 id="{fid}-h">{esc(title)}</h2>'
            f'<p class="cap">{esc(cap)}</p><figure>{chart}</figure>'
            f"<details open><summary>Table view</summary>{tbl}</details>"
            f'<p class="note">Raw data: {links}</p></section>'
        )
    miss = (
        f"<p class=note>Missing runs (figures skipped): {esc(', '.join(missing))}</p>"
        if missing
        else ""
    )
    hw = (
        f"Host for current runs: {esc(meta.get('cpu_model', '?'))}, {meta.get('cpus_online')} CPUs online, "
        f"kernel {esc(meta.get('kernel', '?'))}, {esc(meta.get('compiler', '?'))}, build "
        f"{esc(meta.get('build_type', '?'))} with flags <code>{esc(meta.get('cxx_flags', ''))}</code>, "
        f"Python {esc(meta.get('python', '?'))}."
    )
    return f"""<!doctype html><html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>FlashKV benchmark explorer</title><style>{CSS}</style></head><body>
<a class="skip" href="#main">Skip to content</a><main id="main">
<h1>FlashKV benchmark explorer</h1>
<p>Why sixteen shards looked slower, and what actually limited throughput. Generated by
<code>python3 bench/report.py</code> from raw results; no numbers are typed in by hand.</p>
<p class="meta">{hw} Loopback TCP on one machine; other processes may share the host.
<a href="results.csv" download>Download every row as CSV</a>.</p>
{miss}<nav aria-label="Figures"><ol>{nav}</ol></nav>{"".join(body)}
</main></body></html>"""


def write_csv():
    fields = [
        "run",
        "target",
        "mode",
        "shards",
        "clients",
        "hot",
        "mixed",
        "pipeline",
        "ops",
        "completed",
        "errors",
        "ops_sec",
        "p50_us",
        "p95_us",
        "p99_us",
        "max_us",
        "server_cpu_s",
        "client_cpu_s",
        "rss_kib",
        "repeat",
        "position",
    ]
    n = 0
    with open(os.path.join(OUT, "results.csv"), "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=fields, extrasaction="ignore")
        w.writeheader()
        for path in sorted(glob.glob(os.path.join(RUNS, "*", "results.jsonl"))):
            run = os.path.basename(os.path.dirname(path))
            with open(path) as src:
                for line in src:
                    r = json.loads(line)
                    if "ops_sec" in r and "clients" in r:
                        w.writerow({"run": run, "target": r.get("target", "flashkv"), **r})
                        n += 1
    return n


def markdown(figs):
    out = []
    for _fid, title, cap, _chart, tbl, src in figs:
        # Re-render the HTML table as Markdown.

        cells = re.findall(r"<tr>(.*?)</tr>", tbl)
        rows = [
            [
                html.unescape(re.sub("<.*?>", "", c))
                for c in re.findall(r"<t[hd][^>]*>(.*?)</t[hd]>", r)
            ]
            for r in cells
        ]
        if not rows:
            continue
        out.append(f"### {title}\n\n{cap}\n")
        out.append("| " + " | ".join(rows[0]) + " |")
        out.append("|" + "---|" * len(rows[0]))
        out += ["| " + " | ".join(r) + " |" for r in rows[1:]]
        out.append(f"\nRaw: {', '.join(f'[{s.strip()}]({s.strip()})' for s in src.split(','))}\n")
    return "\n".join(out)


def main():
    os.makedirs(OUT, exist_ok=True)
    figs, missing = figures()
    _, meta, _ = load("lab48-10k-native")
    with open(os.path.join(OUT, "index.html"), "w") as f:
        f.write(page(figs, missing, meta or {}))
    rows = write_csv()
    bm = os.path.join(ROOT, "BENCHMARKS.md")
    start, end = "<!-- generated:start -->", "<!-- generated:end -->"
    with open(bm) as f:
        text = f.read()
    if start in text and end in text:
        text = (
            text[: text.index(start) + len(start)]
            + "\n"
            + markdown(figs)
            + "\n"
            + text[text.index(end) :]
        )
        with open(bm, "w") as f:
            f.write(text)
    print(f"{len(figs)} figures, {rows} CSV rows, missing: {missing or 'none'}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
