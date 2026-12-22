#!/usr/bin/env python3
"""Benchmark orchestrator: starts a fresh server per cell, drives it with the
native load generator (or the original Python client), and writes an isolated
run directory with metadata and raw JSONL. Nothing here edits tracked results.

Examples
  python3 bench/run.py --profile smoke                 # CI-sized, seconds
  python3 bench/run.py --profile original --repeats 5  # the 48 cells, 10k ops
  python3 bench/run.py --profile million --repeats 5   # 1M ops per cell
  python3 bench/run.py --shards 1 16 --clients 50 --mixed 1 --modes memory \\
      --ops 1000000 --repeats 7 --label shard-check

Each result row has the cell, repeat index, position in the run order, the
load generator's JSON, server CPU seconds, peak RSS, and the server's STATS.
"""

import argparse
import datetime
import itertools
import json
import os
import platform
import random
import signal
import socket
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, ROOT)
import client

PROFILES = {
    # name: (shards, clients, hot, mixed, modes, ops)
    "smoke": ([1, 16], [1, 10], [0, 1], [0, 1], ["memory", "sync"], 2000),
    "original": ([1, 16], [1, 10, 50], [0, 1], [0, 1], ["memory", "sync"], 10000),
    "million": ([1, 16], [1, 10, 50], [0, 1], [0, 1], ["memory", "sync"], 1000000),
}


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def sh(cmd):
    try:
        return subprocess.run(
            cmd, cwd=ROOT, capture_output=True, text=True, timeout=10, check=False
        ).stdout.strip()
    except (OSError, subprocess.SubprocessError):
        return ""


def metadata(args, build):
    cache = {}
    try:
        with open(os.path.join(build, "CMakeCache.txt")) as f:
            for line in f:
                if "=" in line and ":" in line.split("=")[0]:
                    k, v = line.rstrip("\n").split("=", 1)
                    cache[k.split(":")[0]] = v
    except OSError:
        pass
    bt = cache.get("CMAKE_BUILD_TYPE", "")
    flags = " ".join(
        x
        for x in [
            cache.get("CMAKE_CXX_FLAGS", ""),
            cache.get(f"CMAKE_CXX_FLAGS_{bt.upper()}", "") if bt else "",
        ]
        if x
    )
    cpu = ""
    try:
        with open("/proc/cpuinfo") as f:
            cpu = next(x.split(":", 1)[1].strip() for x in f if x.startswith("model name"))
    except (OSError, StopIteration):
        pass
    quota = ""
    try:
        with open("/sys/fs/cgroup/cpu.max") as f:
            quota = f.read().strip()
    except OSError:
        pass
    return {
        "format": 2,
        "started_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
        "revision": sh(["git", "rev-parse", "HEAD"]),
        "dirty": bool(sh(["git", "status", "--porcelain", "--untracked-files=no"])),
        "command": " ".join(sys.argv),
        "build_dir": os.path.relpath(build, ROOT),
        "build_type": bt,
        "cxx_flags": flags,
        "compiler": sh([cache.get("CMAKE_CXX_COMPILER", "c++"), "--version"]).split("\n")[0],
        "python": platform.python_version(),
        "kernel": platform.release(),
        "cpu_model": cpu,
        "cpus_online": os.cpu_count(),
        "cgroup_cpu_max": quota,
        "seed": args.seed,
        "warmup_ops": args.warmup,
        "repeats": args.repeats,
        "client": args.client,
        "legacy_server": args.legacy,
        "target": args.target,
        "redis_version": sh(["redis-server", "--version"]) if args.target == "redis" else "",
        "pipeline": args.pipeline,
        "data_version": "flashkv-log-2",
        "units": {
            "ops_sec": "completed requests per second (wall clock)",
            "p50_us/p95_us/p99_us": "microseconds per request",
            "server_cpu_s": "server user+system CPU seconds for the whole cell",
            "rss_kib": "server peak resident set (VmHWM), KiB",
        },
        "note": "Single machine, loopback TCP. Other processes may share the host.",
    }


def proc_cpu(pid):
    with open(f"/proc/{pid}/stat") as f:
        fields = f.read().rsplit(")", 1)[1].split()
    tick = os.sysconf("SC_CLK_TCK")
    return (int(fields[11]) + int(fields[12])) / tick


def proc_hwm(pid):
    with open(f"/proc/{pid}/status") as f:
        return int(next(x for x in f if x.startswith("VmHWM")).split()[1])


def command(port, text):
    with client.connect(port) as s:
        s.sendall(client.frame(text))
        return client.reply(s)


LOADGEN = None
TARGET = "flashkv"
LEGACY = False  # version 1 binary: positional args, fixed port, no STATS
SERVER_CPUS = ""  # taskset CPU list for the server, e.g. "0-1"
CLIENT_CPUS = ""  # taskset CPU list for the load generator


def parse_cpus(spec):
    out = set()
    for part in spec.split(","):
        a, _, b = part.partition("-")
        out.update(range(int(a), int(b or a) + 1))
    return out


def pin(cmd, cpus):
    return ["taskset", "-c", cpus, *cmd] if cpus else cmd


def start_redis(port, mode, workdir):
    persist = {
        "memory": ["--appendonly", "no"],
        "buffered": ["--appendonly", "yes", "--appendfsync", "no"],
        "sync": ["--appendonly", "yes", "--appendfsync", "always"],
        "group": ["--appendonly", "yes", "--appendfsync", "always"],
    }[mode]
    args = [
        "redis-server",
        "--port",
        str(port),
        "--bind",
        "127.0.0.1",
        "--save",
        "",
        "--dir",
        workdir,
        "--daemonize",
        "no",
        *persist,
    ]
    p = subprocess.Popen(
        pin(args, SERVER_CPUS), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL
    )
    for _ in range(500):
        try:
            with socket.create_connection(("127.0.0.1", port), 1):
                return p
        except OSError:
            time.sleep(0.01)
    p.kill()
    raise RuntimeError("redis-server did not start")


def start_server(build, port, shards, mode, path, extra):
    if TARGET == "redis":
        return start_redis(port, mode, os.path.dirname(path))
    if LEGACY:
        args = [os.path.join(build, "server"), str(shards)]
        args += [path] if mode == "sync" else []
        args += [path, "buffered"] if mode == "buffered" else []
        p = subprocess.Popen(args, stderr=subprocess.DEVNULL)
        for _ in range(500):
            try:
                with client.connect(port):
                    return p
            except OSError:
                time.sleep(0.01)
        raise RuntimeError("legacy server did not start")
    args = [
        os.path.join(build, "server"),
        "--shards",
        str(shards),
        "--port",
        str(port),
        "--mode",
        mode,
        "--compact-bytes",
        "0",
        *extra,
    ]
    if mode != "memory":
        args += ["--path", path]
    p = subprocess.Popen(pin(args, SERVER_CPUS), stderr=subprocess.DEVNULL)
    for _ in range(500):
        if p.poll() is not None:
            raise RuntimeError(f"server exited with {p.returncode}: {args}")
        try:
            with client.connect(port):
                return p
        except OSError:
            time.sleep(0.01)
    p.kill()
    raise RuntimeError("server did not start")


def stop_server(p):
    p.send_signal(signal.SIGTERM)
    try:
        p.wait(10)
    except subprocess.TimeoutExpired:
        p.kill()
        p.wait()


def run_cell(args, build, cell, ops):
    shards, clients, hot, mixed, mode = cell
    port = 16379 if LEGACY else free_port()
    with tempfile.TemporaryDirectory(prefix="flashkv-bench-") as d:
        p = start_server(build, port, shards, mode, os.path.join(d, "db"), args.server_arg)
        try:
            if TARGET == "redis":
                subprocess.run(
                    [
                        LOADGEN or os.path.join(build, "loadgen"),
                        "--resp",
                        "--port",
                        str(port),
                        "--clients",
                        "1",
                        "--ops",
                        "0",
                        "--preload",
                    ],
                    check=True,
                    capture_output=True,
                    timeout=60,
                )
            else:
                with client.connect(port) as s:
                    for i in range(100):
                        s.sendall(client.frame(f"SET {i} 0"))
                        assert client.reply(s) == "OK"
            if args.warmup:
                warm = [
                    LOADGEN or os.path.join(build, "loadgen"),
                    "--port",
                    str(port),
                    "--clients",
                    str(clients),
                    "--ops",
                    str(args.warmup),
                    "--seed",
                    "7",
                ]
                subprocess.run(
                    pin(warm, CLIENT_CPUS), check=True, capture_output=True, timeout=args.timeout
                )
            cpu0 = proc_cpu(p.pid)
            if args.client == "native":
                cmd = [
                    LOADGEN or os.path.join(build, "loadgen"),
                    "--port",
                    str(port),
                    "--clients",
                    str(clients),
                    "--ops",
                    str(ops),
                    "--seed",
                    str(args.seed),
                    "--pipeline",
                    str(args.pipeline),
                ]
                cmd += ["--resp"] if TARGET == "redis" else []
                cmd += ["--hot"] if hot else []
                cmd += ["--mixed"] if mixed else []
                out = subprocess.run(
                    pin(cmd, CLIENT_CPUS),
                    capture_output=True,
                    text=True,
                    timeout=args.timeout,
                    check=False,
                )
                row = json.loads(out.stdout)
            else:
                t0 = os.times()
                elapsed, times = client.run_workload(port, clients, ops, bool(hot), bool(mixed))
                t1 = os.times()
                times.sort()

                def q(f):
                    return 1e6 * times[min(len(times) - 1, round(f * (len(times) - 1)))]

                row = {
                    "clients": clients,
                    "ops": ops,
                    "completed": len(times),
                    "errors": 0,
                    "pipeline": 1,
                    "hot": bool(hot),
                    "mixed": bool(mixed),
                    "elapsed_s": elapsed,
                    "ops_sec": len(times) / elapsed,
                    "p50_us": q(0.5),
                    "p95_us": q(0.95),
                    "p99_us": q(0.99),
                    "max_us": 1e6 * times[-1],
                    "samples": len(times),
                    "client_cpu_s": (t1.user - t0.user) + (t1.system - t0.system),
                }
            row["server_cpu_s"] = round(proc_cpu(p.pid) - cpu0, 3)
            row["rss_kib"] = proc_hwm(p.pid)
            if not LEGACY and TARGET == "flashkv":
                row["stats"] = dict(
                    kv.split("=", 1) for kv in command(port, "STATS").split() if "=" in kv
                )
        finally:
            stop_server(p)
    row.update(shards=shards, mode=mode, target=TARGET)
    return row


def main():
    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    ap.add_argument("--profile", choices=PROFILES)
    ap.add_argument("--shards", type=int, nargs="+")
    ap.add_argument("--clients", type=int, nargs="+")
    ap.add_argument("--hot", type=int, nargs="+", choices=[0, 1])
    ap.add_argument("--mixed", type=int, nargs="+", choices=[0, 1])
    ap.add_argument("--modes", nargs="+", choices=["memory", "buffered", "sync", "group"])
    ap.add_argument("--ops", type=int)
    ap.add_argument("--repeats", type=int, default=1)
    ap.add_argument("--warmup", type=int, default=0, help="ops before each measured run")
    ap.add_argument("--pipeline", type=int, default=1)
    ap.add_argument("--client", choices=["native", "python"], default="native")
    ap.add_argument("--seed", type=int, default=42)
    ap.add_argument("--build", default=os.path.join(ROOT, "build"))
    ap.add_argument("--loadgen", help="load generator binary (default: <build>/loadgen)")
    ap.add_argument(
        "--server-arg", action="append", default=[], help="extra server flag (repeatable)"
    )
    ap.add_argument("--label", default="")
    ap.add_argument("--out", default=os.path.join(ROOT, "bench", "runs"))
    ap.add_argument("--timeout", type=int, default=600)
    ap.add_argument("--target", choices=["flashkv", "redis"], default="flashkv")
    ap.add_argument("--server-cpus", default="", help="pin the server with taskset, e.g. 0-1")
    ap.add_argument("--client-cpus", default="", help="pin the load generator, e.g. 2-3")
    ap.add_argument(
        "--legacy",
        action="store_true",
        help="drive a version 1 server binary (port 16379, positional args)",
    )
    args = ap.parse_args()
    global LEGACY, LOADGEN, TARGET, SERVER_CPUS, CLIENT_CPUS
    LEGACY = args.legacy
    SERVER_CPUS, CLIENT_CPUS = args.server_cpus, args.client_cpus
    if CLIENT_CPUS and args.client == "python":
        os.sched_setaffinity(0, parse_cpus(CLIENT_CPUS))
    TARGET = args.target
    LOADGEN = os.path.abspath(args.loadgen) if args.loadgen else None
    base = PROFILES.get(args.profile, PROFILES["original"])
    shards = args.shards or base[0]
    clients = args.clients or base[1]
    hot = args.hot if args.hot is not None else base[2]
    mixed = args.mixed if args.mixed is not None else base[3]
    modes = args.modes or base[4]
    ops = args.ops or base[5]
    cells = list(itertools.product(shards, clients, hot, mixed, modes))
    stamp = datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%d-%H%M%S")
    name = stamp + (f"-{args.label}" if args.label else f"-{args.profile or 'custom'}")
    out = os.path.join(args.out, name)
    os.makedirs(out, exist_ok=True)
    meta = metadata(args, os.path.abspath(args.build))
    meta.update(
        cells=len(cells),
        ops_per_cell=ops,
        profile=args.profile,
        server_cpus=SERVER_CPUS or "unpinned",
        client_cpus=CLIENT_CPUS or "unpinned",
    )
    with open(os.path.join(out, "meta.json"), "w") as f:
        json.dump(meta, f, indent=2)
    rng = random.Random(args.seed)
    failures = 0
    with open(os.path.join(out, "results.jsonl"), "w") as f:
        for rep in range(args.repeats):
            # Alternate the order: forward, reverse, then shuffled, so a slow
            # drift (thermal, noisy neighbour) does not favour one setting.
            order = list(cells)
            if rep % 3 == 1:
                order.reverse()
            elif rep % 3 == 2:
                rng.shuffle(order)
            for pos, cell in enumerate(order):
                try:
                    row = run_cell(args, os.path.abspath(args.build), cell, ops)
                except Exception as e:  # noqa: BLE001 - recorded in the results, not hidden
                    failures += 1
                    row = {
                        "shards": cell[0],
                        "clients": cell[1],
                        "hot": bool(cell[2]),
                        "mixed": bool(cell[3]),
                        "mode": cell[4],
                        "error": repr(e),
                    }
                row.update(repeat=rep, position=pos)
                f.write(json.dumps(row, sort_keys=True) + "\n")
                f.flush()
                print(
                    f"rep {rep} {cell} -> "
                    + (
                        f"{row['ops_sec']:.0f} ops/s p99 {row['p99_us']:.0f}us"
                        if "ops_sec" in row
                        else row["error"]
                    ),
                    flush=True,
                )
    print(out)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
