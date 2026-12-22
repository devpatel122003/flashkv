#!/bin/sh
# Syscall counts (strace -c) and stack samples (gdb, a poor man's profiler;
# perf is not available here) for one server configuration under loadgen.
#   sh bench/profile.sh <label> <loadgen args...> -- <server args...>
# Example:
#   sh bench/profile.sh sync16 --clients 50 --ops 400000 --mixed -- \
#      --shards 16 --mode sync --path /tmp/x/db
# Writes bench/profiles/<label>/{strace.txt,stacks.txt.gz,states.json,loadgen.json}
set -eu
label=$1; shift
lg=""; while [ "$1" != "--" ]; do lg="$lg $1"; shift; done; shift
BUILD=${FLASHKV_BUILD:-build}
out=bench/profiles/$label; mkdir -p "$out"
port=$(python3 -c "import socket; s=socket.socket(); s.bind(('127.0.0.1',0)); print(s.getsockname()[1])")
"$BUILD/server" --port "$port" --compact-bytes 0 "$@" 2>/dev/null &
srv=$!
trap 'kill $srv 2>/dev/null || true' EXIT
sleep 0.3
"$BUILD/loadgen" --port "$port" --clients 1 --ops 0 --preload >/dev/null
# Pass 1: syscall counts over a full loadgen run.
strace -c -f -p "$srv" -o "$out/strace.txt" & st=$!
sleep 0.5
"$BUILD/loadgen" --port "$port" $lg > "$out/loadgen.json"
kill -INT $st; wait $st 2>/dev/null || true
# Pass 2: 30 all-thread stack samples during a second run.
"$BUILD/loadgen" --port "$port" $lg > "$out/loadgen-sampled.json" & lgp=$!
sleep 0.3
: > "$out/stacks.txt"
for i in $(seq 1 30); do
  gdb -p "$srv" -batch -ex "thread apply all bt 12" 2>/dev/null | grep -E "^(#|Thread)" >> "$out/stacks.txt" || true
  echo "--- sample $i" >> "$out/stacks.txt"
  kill -0 $lgp 2>/dev/null || break
  sleep 0.05
done
wait $lgp || true
# What each request thread was doing in each sample (see bench/stacks.py).
python3 bench/stacks.py "$out/stacks.txt" > "$out/states.json"
gzip -f "$out/stacks.txt"
echo "$out"
