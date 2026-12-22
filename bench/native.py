#!/usr/bin/env python3
"""Runs one of the in-process benchmarks (no server, no network) and writes a
run directory with the same metadata as bench/run.py.

  python3 bench/native.py evict 1000000 5    # build/bench_evict, label evict
  python3 bench/native.py inproc 500000 5    # build/bench_inproc, label inproc
"""

import argparse
import datetime
import json
import os
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import run  # noqa: E402

UNITS = {
    "evict": {
        "hit_rate": "hits / (hits+misses) after 100,000 warmup accesses",
        "ops_sec": "store commands per second, one thread, in process",
    },
    "inproc": {
        "ops_sec": "Store::run calls per second, all threads",
        "shard_wait_ms": "total time threads waited for a contended shard mutex",
    },
}


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("kind", choices=UNITS)
    ap.add_argument("args", nargs="*", help="passed to the benchmark binary")
    ap.add_argument("--build", default=os.path.join(run.ROOT, "build"))
    ap.add_argument("--out", default=os.path.join(run.ROOT, "bench", "runs"))
    a = ap.parse_args()
    binary = os.path.join(a.build, f"bench_{a.kind}")
    stamp = datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%d-%H%M%S")
    out = os.path.join(a.out, f"{stamp}-{a.kind}")
    os.makedirs(out)
    meta_args = argparse.Namespace(
        seed=None,
        warmup=0,
        repeats=int(a.args[1]) if len(a.args) > 1 else None,
        client="in-process threads",
        legacy=False,
        target="flashkv",
        pipeline=1,
    )
    meta = run.metadata(meta_args, os.path.abspath(a.build))
    meta.update(
        kind=a.kind,
        units=UNITS[a.kind],
        note="Single machine, in process: no server, no sockets. "
        "Other processes may share the host.",
    )
    with open(os.path.join(out, "meta.json"), "w") as f:
        json.dump(meta, f, indent=2)
    with open(os.path.join(out, "results.jsonl"), "w") as f:
        subprocess.run([binary, *a.args], stdout=f, check=True)
    print(out)


if __name__ == "__main__":
    main()
