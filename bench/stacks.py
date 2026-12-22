#!/usr/bin/env python3
"""Classifies gdb thread stacks (from bench/profile.sh) by what each server
thread was doing, reading frames from the innermost outward.

  python3 bench/stacks.py bench/profiles/<label>/stacks.txt[.gz]
"""

import collections
import gzip
import json
import sys

# First rule that matches any frame in a thread's stack wins (innermost first).
RULES = [
    ("in fdatasync", ("fdatasync",)),
    ("waiting for the group-commit fsync", ("Log::waitDurable",)),
    ("waiting for the log lock", ("LOGLOCK",)),
    ("waiting for a shard lock", ("timedLock",)),
    ("sending a reply", ("__libc_send", "sendto")),
    ("waiting for the next request (recv)", ("__libc_recv", "recvfrom")),
    ("event loop: epoll_wait", ("epoll_wait",)),
    ("running a command", ("Store::", "parseCommand")),
]


def classify(frames):
    """None for threads that never serve requests: the maintenance thread
    (sleeps; the slow-disk knob also sleeps, but inside fdatasync) and the
    accept loop (polls the listening socket)."""
    # timedLock guards both shard locks and the log lock; the caller's line
    # (store.cpp:89, the log-lock helper) tells them apart.
    for i, frame in enumerate(frames[:-1]):
        if "timedLock" in frame and "store.cpp:89" in frames[i + 1]:
            frames = frames[:i] + ["LOGLOCK"] + frames[i + 1 :]
            break
    top = "".join(frames[:2])
    sleeping = "clock_nanosleep" in top and not any("fdatasync" in f for f in frames)
    if sleeping or "poll" in top and "epoll" not in top:
        return None
    for frame in frames:
        for name, keys in RULES:
            if any(k in frame for k in keys):
                return name
    return "other"


def main(path):
    counts = collections.Counter()
    samples = 0
    frames = []
    with gzip.open(path, "rt") if path.endswith(".gz") else open(path) as f:
        for line in f:
            if line.startswith("Thread") or line.startswith("---"):
                if frames:
                    c = classify(frames)
                    if c:
                        counts[c] += 1
                frames = []
                samples += line.startswith("---")
            elif line.startswith("#"):
                frames.append(line)
    total = sum(counts.values())
    out = {
        "samples": samples,
        "thread_stacks": total,
        "states": {k: v for k, v in counts.most_common()},
    }
    print(json.dumps(out, indent=2))


if __name__ == "__main__":
    main(sys.argv[1])
