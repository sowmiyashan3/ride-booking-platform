#!/usr/bin/env bash
# Greedy vs batch matching on the same workload, scarce supply.
#
#   ./scripts/compare_matching.sh                    # 200 drivers, 4 trips/s, 150 s, twice each
#   DRIVERS=300 RATE=5 ./scripts/compare_matching.sh  # plenty of drivers: batch barely helps
#
# The pickup drive takes distance / PICKUP_SPEED seconds, so a shorter pickup
# really does free the driver sooner. Results go to results/matching-<timestamp>/.
set -uo pipefail
cd "$(dirname "$0")/.."
source scripts/lib.sh

BUILD=${BUILD:-build}
DRIVERS=${DRIVERS:-200}
RIDERS=${RIDERS:-600}
RATE=${RATE:-4}
DURATION=${DURATION:-150}
RUNS=${RUNS:-2}
OUT="results/matching-$(date +%Y%m%d-%H%M%S)"
mkdir -p "$OUT"
ulimit -n 65536 2>/dev/null || true

python3 - "$OUT" <<'PY'
import json, sys
c = json.load(open("config/config.json"))
def set_mode(d, mode):
    for k, v in d.items():
        if k == "matching_mode": d[k] = mode
        elif isinstance(v, dict): set_mode(v, mode)
for mode in ("greedy", "batch"):
    set_mode(c, mode)
    json.dump(c, open(f"{sys.argv[1]}/config_{mode}.json", "w"), indent=2)
PY

for run in $(seq 1 "$RUNS"); do
  for mode in greedy batch; do
    label="${mode}_${run}"
    echo "==> run $run: $mode"
    stop_everything
    ./scripts/setup_db.sh --reset >/dev/null || exit 1
    CONFIG="$OUT/config_$mode.json" start_server "$OUT/server_$label.log"
    "$BUILD/uberlite_sim" --drivers "$DRIVERS" --riders "$RIDERS" --trip-rate "$RATE" --duration "$DURATION" \
      --drain 60 --pickup-speed 25 --ride-s 20 --radius-km 8 --report "$OUT/report_$label.json" > "$OUT/sim_$label.txt" 2>&1
    curl -s -m 5 localhost:8080/v1/stats > "$OUT/stats_$label.json"
    kill -INT "$SERVER"; wait "$SERVER" 2>/dev/null
  done
done

python3 - "$OUT" "$RUNS" <<'PY' | tee "$OUT/summary.txt"
import json, sys
out, runs = sys.argv[1], int(sys.argv[2])
print(f"{'run':10s} {'completed':>9s} {'expired':>7s} {'pickup avg':>10s} {'p90':>6s} {'offer p50':>9s} {'solve p99':>9s} {'dbl':>3s}")
for r in range(1, runs + 1):
    for mode in ("greedy", "batch"):
        s = json.load(open(f"{out}/stats_{mode}_{r}.json")); c = s["counters"]; L = s["latency"]
        p = L["matched_pickup_m"]
        print(f"{mode+'_'+str(r):10s} {c['trips_completed']:9d} {c['trips_expired']:7d} {p['mean']:9.0f}m {p['p90']:5d}m "
              f"{L['match_dispatch_us']['p50']/1e6:8.2f}s {L['batch_solve_us']['p99']/1000:7.1f}ms {c['double_assign_violations']:3d}")
PY
echo "==> saved in $OUT"
