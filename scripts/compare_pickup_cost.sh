#!/usr/bin/env bash
# Straight-line vs road-travel-time matching, on a real road network.
#
#   ./scripts/compare_pickup_cost.sh                       # Utrecht graph (data/roads-utrecht.bin)
#   ROADS=data/roads.bin CENTER=32.78,-96.80 RADIUS=8 ./scripts/compare_pickup_cost.sh   # your Dallas graph
#
# Drivers and pickups are placed on real streets. A pickup takes as long as the real
# drive on the road graph (x TIME_SCALE, so a 4-minute drive takes 1 simulated minute),
# so picking the driver who is truly closest by road frees drivers sooner.
# Runs greedy and batch matching, each with pickup_cost = distance and = eta.
# The service area must cover the city: ./scripts/add_service_area.sh <name> <bounds>.
set -uo pipefail
cd "$(dirname "$0")/.."
source scripts/lib.sh
BUILD=${BUILD:-build}
ROADS=${ROADS:-data/roads-utrecht.bin}
CENTER=${CENTER:-52.094,5.09}
RADIUS=${RADIUS:-4.5}
DRIVERS=${DRIVERS:-250}
RIDERS=${RIDERS:-600}
RATE=${RATE:-3}
DURATION=${DURATION:-150}
TIME_SCALE=${TIME_SCALE:-0.25}
RUNS=${RUNS:-2}
MODES=${MODES:-"greedy batch"}
OUT="results/pickup-cost-$(date +%Y%m%d-%H%M%S)"
mkdir -p "$OUT"
ulimit -n 65536 2>/dev/null || true
[[ -f "$ROADS" ]] || { echo "no road graph at $ROADS (build one with ./build/build_road_graph)"; exit 1; }

python3 - "$OUT" "$ROADS" <<'PY'
import json, sys
out, roads = sys.argv[1], sys.argv[2]
base = json.load(open("config/config.json"))
for mode in ("greedy", "batch"):
    for cost in ("distance", "eta"):
        c = json.loads(json.dumps(base)); u = c["custom_config"]["uberlite"]
        # max_speed_mps: pickups are time-compressed, so simulated cars move faster than real ones.
        u.update({"road_graph": roads, "pickup_cost": cost, "matching_mode": mode, "max_speed_mps": 200})
        json.dump(c, open(f"{out}/config_{mode}_{cost}.json", "w"), indent=2)
PY

for run in $(seq 1 "$RUNS"); do
  for mode in $MODES; do
    for cost in distance eta; do
      label="${mode}_${cost}_${run}"
      echo "==> $label"
      stop_everything
      ./scripts/setup_db.sh --reset >/dev/null || exit 1
      CONFIG="$OUT/config_${mode}_${cost}.json" start_server "$OUT/server_$label.log"
      "$BUILD/uberlite_sim" --drivers "$DRIVERS" --riders "$RIDERS" --trip-rate "$RATE" --duration "$DURATION" \
        --drain 60 --roads "$ROADS" --pickup-time-scale "$TIME_SCALE" --ride-s 20 --center "$CENTER" \
        --radius-km "$RADIUS" --report "$OUT/report_$label.json" > "$OUT/sim_$label.txt" 2>&1
      curl -s -m 5 localhost:8080/v1/stats > "$OUT/stats_$label.json"
      kill -INT "$SERVER"; wait "$SERVER" 2>/dev/null
    done
  done
done

python3 - "$OUT" "$RUNS" "$MODES" <<'PY' | tee "$OUT/summary.txt"
import json, sys
out, runs, modes = sys.argv[1], int(sys.argv[2]), sys.argv[3].split()
print(f"{'run':22s} {'completed':>9s} {'expired':>7s} {'drive avg':>9s} {'p90':>6s} {'crow avg':>8s} {'offer p50':>9s} {'eta p99':>8s} {'dbl':>3s}")
for r in range(1, runs + 1):
    for mode in modes:
        for cost in ("distance", "eta"):
            l = f"{mode}_{cost}_{r}"
            s = json.load(open(f"{out}/stats_{l}.json")); c = s["counters"]; L = s["latency"]
            rep = json.load(open(f"{out}/report_{l}.json"))["client"]
            d = rep["pickup_drive_s"]
            print(f"{l:22s} {c['trips_completed']:9d} {c['trips_expired']:7d} {d['mean']:8.1f}s {d['p90']:5.0f}s "
                  f"{rep['pickup_crow_m_mean']:7.0f}m {L['match_dispatch_us']['p50']/1000:8.1f}ms "
                  f"{L['eta_query_us']['p99']/1000:6.2f}ms {c['double_assign_violations']:3d}")
PY
echo "==> saved in $OUT"
