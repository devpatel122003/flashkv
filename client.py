"""FlashKV command-line client, demo and original Python benchmark.

  python3 client.py demo          # pipelined demo with a forced restart
  python3 client.py bench 10000   # original 48-cell Python benchmark
  python3 client.py SET counter 9 # send one command to 127.0.0.1:16379

FLASHKV_PORT overrides the port and FLASHKV_BUILD the build directory.
"""

import functools
import itertools
import json
import operator
import os
import random
import socket
import statistics
import struct
import subprocess
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager

PORT = int(os.environ.get("FLASHKV_PORT", "16379"))
BUILD = os.environ.get("FLASHKV_BUILD", "build")


def connect(port=None):
    return socket.create_connection(("127.0.0.1", port or PORT), 5)


def frame(s):
    b = s.encode()
    return struct.pack("!I", len(b)) + b


def reply(s):
    n = struct.unpack("!I", s.recv(4, socket.MSG_WAITALL))[0]
    return s.recv(n, socket.MSG_WAITALL).decode()


@contextmanager
def server(shards, path, extra=()):
    args = [f"{BUILD}/server", str(shards)] + ([path] if path else [])
    args += ["--port", str(PORT), *extra]
    p = subprocess.Popen(args)
    try:
        for _ in range(300):
            time.sleep(0.01)
            if p.poll() is not None:
                raise RuntimeError("server exited")
            try:
                with connect():
                    break
            except OSError:
                continue
        yield p
    finally:
        p.kill()
        p.wait()


def demo():
    with tempfile.TemporaryDirectory() as d:
        path = d + "/db"
        with server(4, path), connect() as s:
            data = b"".join(
                map(
                    frame,
                    [
                        "SET a 5",
                        "GET a",
                        "INCR a",
                        "SET b x",
                        "EXPIRE b 1",
                        "SNAPSHOT",
                        "INCR a",
                    ],
                )
            )
            s.sendall(data[:2])
            time.sleep(0.01)
            s.sendall(data[2:])
            got = [reply(s) for _ in range(7)]
            print(got)
            assert got == ["OK", "5", "6", "OK", "1", "OK", "7"]
            with connect() as bad:
                bad.sendall(struct.pack("!I", 65537))
                assert not bad.recv(1)
            with connect() as slow:
                slow.sendall(b"x")
                time.sleep(2.3)
                assert not slow.recv(1)
        with server(4, path), connect() as s:
            s.sendall(frame("MGET a b"))
            print(r := reply(s))
            assert r == "7 (nil)"


def run_workload(port, clients, n, hot, mixed):
    """Original Python load: one thread and connection per client, one
    request in flight, seed 42 + client index. Returns (seconds, latencies)."""

    def work(i):
        rng = random.Random(i + 42)
        times = []
        with connect(port) as s:
            for _ in range(i, n, clients):
                op = "INCR" if mixed and rng.random() < 0.2 else "GET"
                key = 0 if hot and rng.random() < 0.9 else rng.randrange(100)
                t = time.perf_counter()
                s.sendall(frame(f"{op} {key}"))
                assert reply(s).isdigit()
                times.append(time.perf_counter() - t)
        return times

    start = time.perf_counter()
    with ThreadPoolExecutor(clients) as pool:
        times = functools.reduce(operator.iadd, pool.map(work, range(clients)), [])
    return time.perf_counter() - start, times


def bench(n):
    for shards, clients, hot, mixed, sync in itertools.product(
        [1, 16], [1, 10, 50], [False, True], [False, True], [False, True]
    ):
        with (
            tempfile.TemporaryDirectory() as d,
            server(shards, d + "/db" if sync else "") as p,
        ):
            with connect() as s:
                for i in range(100):
                    s.sendall(frame(f"SET {i} 0"))
                    reply(s)

            elapsed, times = run_workload(PORT, clients, n, hot, mixed)
            with open(f"/proc/{p.pid}/status") as f:
                rss = next(x for x in f if x.startswith("VmHWM")).split()[1]
            with open(f"/proc/{p.pid}/stat") as f:
                cpu = sum(map(int, f.read().split()[13:15]))
            print(
                json.dumps(
                    {
                        "shards": shards,
                        "clients": clients,
                        "hot": hot,
                        "mixed": mixed,
                        "sync": sync,
                        "n": n,
                        "ops_sec": n / elapsed,
                        "p99_ms": 1000 * statistics.quantiles(times, n=100)[98],
                        "rss_kib": int(rss),
                        "cpu_ticks": cpu,
                    }
                ),
                flush=True,
            )


if __name__ == "__main__":
    if sys.argv[1] == "demo":
        demo()
    elif sys.argv[1] == "bench":
        bench(int(sys.argv[2]) if len(sys.argv) > 2 else 10000)
    else:
        with connect() as s:
            s.sendall(frame(" ".join(sys.argv[1:])))
            print(reply(s))
