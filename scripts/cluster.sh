#!/usr/bin/env bash
# Run several uber-lite nodes on one machine (each owns part of the city).
#
#   ./scripts/cluster.sh start 3            # nodes on :8080 :8081 :8082 (logs in data/cluster/)
#   ./scripts/cluster.sh stop
#   ./build/uberlite_sim --nodes 127.0.0.1:8080,127.0.0.1:8081,127.0.0.1:8082 ...
#
# Every node gets its own config (port, trace directory, cluster.node_id) generated
# from BASE (default config/config.json). They share Postgres and Redis.
# On separate machines: give each node the same "cluster.nodes" list with the
# addresses clients use to reach them, and its own "node_id" (or UL_NODE_ID=k).
set -euo pipefail
cd "$(dirname "$0")/.."
BUILD=${BUILD:-build}
BASE=${BASE:-config/config.json}
SHARD_RES=${SHARD_RES:-6}
DIR=data/cluster
mkdir -p "$DIR"

stop() {
  for f in "$DIR"/node*.pid; do
    [[ -f "$f" ]] || continue
    kill -INT "$(cat "$f")" 2>/dev/null || true
    rm -f "$f"
  done
  sleep 1
}

case "${1:-}" in
  stop) stop; echo "cluster stopped"; exit 0 ;;
  start) ;;
  *) echo "usage: $0 start N | stop" >&2; exit 2 ;;
esac
N=${2:-2}
stop
python3 - "$BASE" "$N" "$SHARD_RES" "$DIR" <<'PY'
import json, sys
base, n, res, d = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), sys.argv[4]
nodes = [f"http://127.0.0.1:{8080 + i}" for i in range(n)]
for i in range(n):
    c = json.load(open(base))
    c["listeners"] = [{"address": "127.0.0.1", "port": 8080 + i, "https": False}]
    u = c["custom_config"]["uberlite"]
    u["cluster"] = {"node_id": i, "nodes": nodes, "shard_resolution": res}
    u["trace_dir"] = f"./data/traces-node{i}"
    json.dump(c, open(f"{d}/node{i}.json", "w"), indent=2)
PY
for i in $(seq 0 $((N - 1))); do
  "$BUILD/uberlite_server" "$DIR/node$i.json" > "$DIR/node$i.log" 2>&1 &
  echo $! > "$DIR/node$i.pid"
done
for i in $(seq 0 $((N - 1))); do
  for _ in $(seq 1 150); do
    curl -s -m 1 "localhost:$((8080 + i))/health" 2>/dev/null | grep -q '"ready":true' && break
    sleep 0.1
  done
  curl -s -m 1 "localhost:$((8080 + i))/health" | grep -q '"ready":true' || { echo "node $i did not start: see $DIR/node$i.log"; exit 1; }
done
echo "$N nodes up: $(seq -s, 8080 $((8079 + N)) | sed 's/\([0-9]*\)/127.0.0.1:\1/g')  (shards at H3 res $SHARD_RES)"
