#!/usr/bin/env bash
# greedy vs batch vs auto (per-zone) matching, on a city with one busy downtown.
#
#   ./scripts/compare_auto.sh
#
# HOT_SHARE of all trips start within HOT_KM of downtown, while drivers are spread
# evenly: drivers are scarce downtown and plentiful elsewhere. "auto" should get
# batch's shorter pickups downtown while keeping greedy's instant offers elsewhere.
set -uo pipefail
cd "$(dirname "$0")/.."
source scripts/lib.sh
BUILD=${BUILD:-build}
ROADS=${ROADS:-data/roads-utrecht.bin}
CENTER=${CENTER:-52.094,5.09}
RADIUS=${RADIUS:-4.5}
HOTSPOT=${HOTSPOT:-52.0907,5.1214}
HOT_KM=${HOT_KM:-1.2}
HOT_SHARE=${HOT_SHARE:-0.7}
DRIVERS=${DRIVERS:-600}
RIDERS=${RIDERS:-800}
RATE=${RATE:-4}
DURATION=${DURATION:-120}
TIME_SCALE=${TIME_SCALE:-0.25}
RUNS=${RUNS:-2}
OUT="results/auto-$(date +%Y%m%d-%H%M%S)"
mkdir -p "$OUT"
ulimit -n 65536 2>/dev/null || true

python3 - "$OUT" "$ROADS" <<'PY'
import json, sys
out, roads = sys.argv[1], sys.argv[2]
base = json.load(open("config/config.json"))
for mode in ("greedy", "batch", "auto"):
    c = json.loads(json.dumps(base)); u = c["custom_config"]["uberlite"]
    u.update({"road_graph": roads, "pickup_cost": "eta", "matching_mode": mode, "max_speed_mps": 200})
    json.dump(c, open(f"{out}/config_{mode}.json", "w"), indent=2)
PY

for run in $(seq 1 "$RUNS"); do
  for mode in greedy batch auto; do
    label="${mode}_${run}"
    echo "==> $label"
    stop_everything
    ./scripts/setup_db.sh --reset >/dev/null || exit 1
    CONFIG="$OUT/config_$mode.json" start_server "$OUT/server_$label.log"
    "$BUILD/uberlite_sim" --drivers "$DRIVERS" --riders "$RIDERS" --trip-rate "$RATE" --duration "$DURATION" \
      --drain 60 --roads "$ROADS" --pickup-time-scale "$TIME_SCALE" --ride-s 20 --center "$CENTER" --radius-km "$RADIUS" \
      --hotspot "$HOTSPOT,$HOT_KM,$HOT_SHARE" --report "$OUT/report_$label.json" > "$OUT/sim_$label.txt" 2>&1
    curl -s -m 5 localhost:8080/v1/stats > "$OUT/stats_$label.json"
    kill -INT "$SERVER"; wait "$SERVER" 2>/dev/null
  done
done

python3 - "$OUT" "$RUNS" <<'PY' | tee "$OUT/summary.txt"
import json, sys
out, runs = sys.argv[1], int(sys.argv[2])
print(f"{'run':10s} {'completed':>9s} | {'downtown: pickup avg':>20s} {'p90':>5s} {'wait p50':>9s} | {'elsewhere: pickup avg':>21s} {'p90':>5s} {'wait p50':>9s} | {'zones->batch':>12s}")
for r in range(1, runs + 1):
    for mode in ("greedy", "batch", "auto"):
        l = f"{mode}_{r}"
        s = json.load(open(f"{out}/stats_{l}.json")); c = s["counters"]
        rep = json.load(open(f"{out}/report_{l}.json"))["client"]
        h, e = rep["pickup_drive_hot_s"], rep["pickup_drive_rest_s"]
        hw, ew = rep["booking_to_matched_hot_ms"], rep["booking_to_matched_rest_ms"]
        print(f"{l:10s} {c['trips_completed']:9d} | {h['mean']:19.0f}s {h['p90']:4.0f}s {hw['p50']:7.0f}ms | "
              f"{e['mean']:20.0f}s {e['p90']:4.0f}s {ew['p50']:7.0f}ms | {c['zone_switches_to_batch']:12d}")
PY
echo "==> saved in $OUT"
