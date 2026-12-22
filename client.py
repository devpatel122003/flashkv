import functools
import itertools
import json
import operator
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


def connect():
    return socket.create_connection(("127.0.0.1", 16379), 5)


def frame(s):
    b = s.encode()
    return struct.pack("!I", len(b)) + b


def reply(s):
    n = struct.unpack("!I", s.recv(4, socket.MSG_WAITALL))[0]
    return s.recv(n, socket.MSG_WAITALL).decode()


@contextmanager
def server(shards, path):
    p = subprocess.Popen(["build/server", str(shards)] + ([path] if path else []))
    try:
        for _ in range(100):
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

            def work(i, clients=clients, mixed=mixed, hot=hot):
                rng = random.Random(i + 42)
                times = []
                with connect() as s:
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
                times = functools.reduce(
                    operator.iadd, pool.map(work, range(clients)), []
                )
            elapsed = time.perf_counter() - start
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
