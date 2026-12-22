#!/bin/sh
# FlashKV recovery demo: pipelined writes, an expiring key, compaction,
# SIGKILL, restart. Uses a temporary directory that is deleted at the end.
#   sh docs/demo/demo.sh            (after cmake --build build)
set -eu
cd "$(dirname "$0")/../.."
BUILD=${FLASHKV_BUILD:-build}
export FLASHKV_PORT=${FLASHKV_PORT:-17379}
DATA=$(mktemp -d /tmp/flashkv-demo-XXXXXX)
PID=""
cleanup() { [ -n "$PID" ] && kill "$PID" 2>/dev/null; rm -rf "$DATA"; }
trap cleanup EXIT INT TERM

start() {
  "$BUILD/server" --shards 4 --mode group --path "$DATA/db" --port "$FLASHKV_PORT" &
  PID=$!
  i=0
  until python3 -c "import socket,os; socket.create_connection(('127.0.0.1', int(os.environ['FLASHKV_PORT'])), 1).close()" 2>/dev/null; do
    i=$((i + 1)); [ $i -gt 300 ] && { echo "server did not start"; exit 1; }; sleep 0.01
  done
}
run() { printf '$ %s\n' "$*"; python3 client.py "$@"; }
# expect "<reply>" <command...>: print like run, then fail unless it matches.
expect() {
  want=$1; shift; printf '$ %s\n' "$*"; got=$(python3 client.py "$@"); echo "$got"
  [ "$got" = "$want" ] || { echo "FAILED: expected '$want'"; exit 1; }
}

echo "# 1. Start a durable server (group commit, 4 shards)"
start
echo "# 2. Six commands in one write, replies in order"
python3 - <<'PY'
import client, os
with client.connect() as s:
    cmds = ["SET counter 5", "INCR counter", "INCR counter", "SET code 1234", "EXPIRE code 1", "TTL code"]
    s.sendall(b"".join(client.frame(c) for c in cmds))
    for c in cmds:
        print(f"  {c:<15} -> {client.reply(s)}")
PY
echo "# 3. Compact: snapshot the state and start a new log segment, then write again"
run SNAPSHOT
expect 8 INCR counter
echo "# 4. Kill the server with SIGKILL (no shutdown, no final flush)"
kill -9 "$PID"; wait "$PID" 2>/dev/null || true; PID=""
echo "  killed; waiting 1.2 s so 'code' passes its expiry while the server is down"
sleep 1.2
echo "# 5. Restart and read back"
start
expect "8 (nil)" MGET counter code
expect -2 TTL code
echo "# checked: counter survived (8), the expired key stayed gone"
