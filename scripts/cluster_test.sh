#!/usr/bin/env bash
# Multi-node checks.
#
#   ./scripts/cluster_test.sh            # A: 1 node vs NODES nodes, same load   B: kill -9 one node mid-run
#
# A shows what splitting the city costs (trips near a border only see their own
# node's drivers) and that nothing breaks (0 double bookings, invariants clean).
# B shows failure isolation: while node 1 is dead, node 0's area keeps booking;
# after node 1 restarts it recovers ITS trips and they all finish.
set -uo pipefail
cd "$(dirname "$0")/.."
source scripts/lib.sh
BUILD=${BUILD:-build}
NODES=${NODES:-2}
DRIVERS=${DRIVERS:-2000}
RIDERS=${RIDERS:-1000}
RATE=${RATE:-20}
DURATION=${DURATION:-60}
KILL_AT=${KILL_AT:-25}
DOWN_FOR=${DOWN_FOR:-15}
OUT="results/cluster-$(date +%Y%m%d-%H%M%S)"
mkdir -p "$OUT"
ulimit -n 65536 2>/dev/null || true
PSQL="psql -h 127.0.0.1 -U uberlite -d uberlite -tA"
export PGPASSWORD=uberlite
node_list() { seq -s, 8080 $((8079 + $1)) | sed 's/\([0-9]*\)/127.0.0.1:\1/g'; }

collect() {  # $1 = n nodes, $2 = label
  for i in $(seq 0 $(($1 - 1))); do curl -s -m 5 "localhost:$((8080 + i))/v1/stats" > "$OUT/stats_$2_node$i.json"; done
}

run_sim() {  # $1 = n nodes, $2 = label, rest = extra sim args
  local n=$1 label=$2; shift 2
  "$BUILD/uberlite_sim" --nodes "$(node_list "$n")" --drivers "$DRIVERS" --riders "$RIDERS" --trip-rate "$RATE" \
    --duration "$DURATION" --drain 40 --report "$OUT/report_$label.json" "$@" > "$OUT/sim_$label.txt" 2>&1
}

echo "== A. same load on 1 node and on $NODES nodes"
for n in 1 "$NODES"; do
  stop_everything; ./scripts/cluster.sh stop >/dev/null
  ./scripts/setup_db.sh --reset >/dev/null || exit 1
  redis-cli DEL ul:rider_node >/dev/null
  ./scripts/cluster.sh start "$n" || exit 1
  run_sim "$n" "scale_${n}"
  collect "$n" "scale_${n}"
  $PSQL -f scripts/check_invariants.sql > "$OUT/invariants_scale_${n}.txt" 2>&1
  $PSQL -c "SELECT node_id, count(*) FROM trips GROUP BY node_id ORDER BY 1" > "$OUT/trips_by_node_scale_${n}.txt"
  ./scripts/cluster.sh stop >/dev/null
done

echo "== B. kill -9 node 1 at t=${KILL_AT}s for ${DOWN_FOR}s"
./scripts/setup_db.sh --reset >/dev/null || exit 1
redis-cli DEL ul:rider_node >/dev/null
./scripts/cluster.sh start "$NODES" || exit 1
run_sim "$NODES" chaos &
SIM=$!
sleep "$KILL_AT"
T_KILL=$($PSQL -c "SELECT now()")
kill -9 "$(cat data/cluster/node1.pid)"; rm -f data/cluster/node1.pid
echo "   node 1 killed at $T_KILL"
sleep "$DOWN_FOR"
T_UP=$($PSQL -c "SELECT now()")
"$BUILD/uberlite_server" data/cluster/node1.json > data/cluster/node1.restart.log 2>&1 &
echo $! > data/cluster/node1.pid
for _ in $(seq 1 150); do curl -s -m 1 localhost:8081/health | grep -q '"ready":true' && break; sleep 0.1; done
echo "   node 1 back at $T_UP: $(curl -s localhost:8081/health)"
wait $SIM
collect "$NODES" chaos
$PSQL -c "SELECT node_id, count(*) FROM trips WHERE created_at BETWEEN '$T_KILL' AND '$T_UP' GROUP BY node_id ORDER BY 1" > "$OUT/booked_during_outage.txt"
$PSQL -c "SELECT node_id, state, count(*) FROM trips WHERE state IN ('REQUESTED','MATCHED','DRIVER_ARRIVED','IN_PROGRESS') GROUP BY 1,2" > "$OUT/still_active_after.txt"
$PSQL -f scripts/check_invariants.sql > "$OUT/invariants_chaos.txt" 2>&1
grep -h "recovery" data/cluster/node1.restart.log | tail -2 > "$OUT/node1_recovery.txt"
./scripts/cluster.sh stop >/dev/null

python3 - "$OUT" "$NODES" <<'PY' | tee "$OUT/summary.txt"
import json, sys, glob, os
out, nodes = sys.argv[1], int(sys.argv[2])
def agg(label, n):
    tot, hist = {}, {}
    for i in range(n):
        s = json.load(open(f"{out}/stats_{label}_node{i}.json"))
        for k, v in s["counters"].items(): tot[k] = tot.get(k, 0) + v
        for k, h in s["latency"].items():
            a = hist.setdefault(k, {"count": 0, "sum": 0, "p99": 0})
            a["count"] += h["count"]; a["sum"] += h["mean"] * h["count"]; a["p99"] = max(a["p99"], h["p99"])
    return tot, hist
def mean(h, k): return h[k]["sum"] / h[k]["count"] if h[k]["count"] else 0
def inv(label):
    body = open(f"{out}/invariants_{label}.txt").read().split("summary:")[0]
    bad = [l for l in body.splitlines() if "|" in l]  # each check prints only offending rows
    return "clean" if not bad else f"{len(bad)} VIOLATIONS (see file)"
print("A. same load (%s)" % os.path.basename(out))
for n in (1, nodes):
    c, h = agg(f"scale_{n}", n)
    print(f"  {n} node(s): matched {c['trips_matched']:5d}  completed {c['trips_completed']:5d}  expired {c['trips_expired']:3d}  "
          f"pickup avg {mean(h,'matched_pickup_m'):5.0f} m  offer p99 {h['match_dispatch_us']['p99']/1000:6.1f} ms  "
          f"handoffs {c['cluster_handoffs']:4d}  redirects {c['cluster_redirects']}  relayed pushes {c['cluster_pushes_relayed']:5d}  "
          f"double {c['double_assign_violations']}  invariants {inv(f'scale_{n}')}")
    print("     trips per node:", open(f"{out}/trips_by_node_scale_{n}.txt").read().split())
c, h = agg("chaos", nodes)
print("B. kill -9 node 1")
print("   booked during the outage, per node:", open(f"{out}/booked_during_outage.txt").read().split())
print("   unfinished trips after the run:", open(f"{out}/still_active_after.txt").read().split() or "none")
print("   node 1 recovery:", open(f"{out}/node1_recovery.txt").read().strip())
print(f"   double bookings {c['double_assign_violations']}, invariants {inv('chaos')}")
PY
echo "saved in $OUT"
