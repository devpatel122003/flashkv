#!/usr/bin/env python3
"""Recovery time and memory per key.

For each key count: load N keys (16-byte values) into a buffered-mode server,
record RSS, SIGKILL it, and time a restart that replays the whole log. Then
take a SNAPSHOT, SIGKILL again, and time a restart from the snapshot.
"Recovery time" is from process start until the port accepts a connection.

  python3 bench/recovery.py --keys 10000 100000 1000000 --repeats 3
"""

import argparse
import datetime
import json
import os
import signal
import socket
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "bench"))
import run  # noqa: E402  (metadata helpers)


def frame(text):
    b = text.encode()
    return len(b).to_bytes(4, "big") + b


def start(build, port, path, shards):
    t = time.perf_counter()
    p = subprocess.Popen(
        [
            os.path.join(build, "server"),
            "--port",
            str(port),
            "--shards",
            str(shards),
            "--mode",
            "buffered",
            "--path",
            path,
            "--compact-bytes",
            "0",
            "--idle-ms",
            "60000",
        ],
        stderr=subprocess.PIPE,
        text=True,
    )
    while True:
        if p.poll() is not None:
            raise RuntimeError(p.stderr.read())
        try:
            socket.create_connection(("127.0.0.1", port), 1).close()
            return p, time.perf_counter() - t
        except OSError:
            time.sleep(0.002)


def call(port, text):
    with socket.create_connection(("127.0.0.1", port), 30) as s:
        s.sendall(frame(text))
        n = int.from_bytes(recv(s, 4), "big")
        return recv(s, n).decode()


def recv(s, n):
    out = b""
    while len(out) < n:
        chunk = s.recv(n - len(out))
        if not chunk:
            raise ConnectionError("closed")
        out += chunk
    return out


def load(port, n, batch=2000):
    with socket.create_connection(("127.0.0.1", port), 30) as s:
        for start_at in range(0, n, batch):
            count = min(batch, n - start_at)
            s.sendall(
                b"".join(frame(f"SET key:{i} {i:016d}") for i in range(start_at, start_at + count))
            )
            for _ in range(count):
                size = int.from_bytes(recv(s, 4), "big")
                assert recv(s, size) == b"OK"


def rss_kib(pid, field="VmRSS"):
    with open(f"/proc/{pid}/status") as f:
        return int(next(x for x in f if x.startswith(field)).split()[1])


def kill(p):
    p.send_signal(signal.SIGKILL)
    p.wait()
    p.stderr.close()


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--keys", type=int, nargs="+", default=[10000, 100000])
    ap.add_argument("--repeats", type=int, default=3)
    ap.add_argument("--shards", type=int, default=16)
    ap.add_argument("--build", default=os.path.join(ROOT, "build"))
    ap.add_argument("--out", default=os.path.join(ROOT, "bench", "runs"))
    ap.add_argument("--label", default="recovery")
    args = ap.parse_args()
    args.seed, args.warmup, args.client, args.pipeline = 0, 0, "python", 2000
    args.legacy, args.target = False, "flashkv"
    stamp = datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%d-%H%M%S")
    out = os.path.join(args.out, f"{stamp}-{args.label}")
    os.makedirs(out)
    meta = run.metadata(args, os.path.abspath(args.build))
    meta.update(
        kind="recovery",
        value_bytes=16,
        key_format="key:<i>",
        shards=args.shards,
        units={
            "recovery_s": "process start until the port accepts (seconds)",
            "rss_kib": "server VmRSS after loading, KiB",
            "bytes_per_key": "(RSS loaded - RSS empty) / keys",
        },
    )
    with open(os.path.join(out, "meta.json"), "w") as f:
        json.dump(meta, f, indent=2)
    with open(os.path.join(out, "results.jsonl"), "w") as f:
        for rep in range(args.repeats):
            for n in args.keys:
                with tempfile.TemporaryDirectory(prefix="flashkv-recovery-") as d:
                    path = os.path.join(d, "db")
                    port = run.free_port()
                    p, _ = start(args.build, port, path, args.shards)
                    empty = rss_kib(p.pid)
                    t = time.perf_counter()
                    load(port, n)
                    load_s = time.perf_counter() - t
                    loaded = rss_kib(p.pid)
                    kill(p)  # crash: no snapshot, whole log replays
                    log_bytes = sum(
                        os.path.getsize(os.path.join(d, x)) for x in os.listdir(d) if ".log." in x
                    )
                    p, from_log = start(args.build, port, path, args.shards)
                    keys = call(port, "STATS").split(" keys=")[1].split()[0]
                    assert int(keys) == n, (keys, n)
                    assert call(port, f"GET key:{n - 1}") == f"{n - 1:016d}"
                    assert call(port, "SNAPSHOT") == "OK"
                    kill(p)
                    snap_bytes = max(
                        os.path.getsize(os.path.join(d, x)) for x in os.listdir(d) if ".snap." in x
                    )
                    p, from_snap = start(args.build, port, path, args.shards)
                    assert call(port, f"GET key:{n // 2}") == f"{n // 2:016d}"
                    kill(p)
                row = {
                    "keys": n,
                    "repeat": rep,
                    "load_s": round(load_s, 3),
                    "recovery_log_s": round(from_log, 4),
                    "recovery_snapshot_s": round(from_snap, 4),
                    "log_bytes": log_bytes,
                    "snapshot_bytes": snap_bytes,
                    "rss_empty_kib": empty,
                    "rss_kib": loaded,
                    "bytes_per_key": round((loaded - empty) * 1024 / n, 1),
                }
                f.write(json.dumps(row, sort_keys=True) + "\n")
                f.flush()
                print(row, flush=True)
    print(out)


if __name__ == "__main__":
    main()
