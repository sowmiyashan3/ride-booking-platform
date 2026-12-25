#!/usr/bin/env bash
# one-command benchmark: fresh DB, server, simulator, results in results/<time>/ (PERF=1 adds a CPU profile)
set -uo pipefail
cd "$(dirname "$0")/.."
source scripts/lib.sh

BUILD=${BUILD:-build}
DRIVERS=${DRIVERS:-5000}
RIDERS=${RIDERS:-2500}
RATE=${RATE:-40}
DURATION=${DURATION:-60}
SIM_THREADS=${SIM_THREADS:-4}
OUT="results/$(date +%Y%m%d-%H%M%S)-d${DRIVERS}-r${RATE}"
mkdir -p "$OUT"

ulimit -n 1048576 2>/dev/null || ulimit -n 65536 2>/dev/null || echo "warning: could not raise open-file limit ($(ulimit -n))"

echo "==> stopping old servers"
stop_everything
echo "==> resetting database"
./scripts/setup_db.sh --reset >/dev/null || exit 1

echo "==> core microbenchmarks"
"$BUILD/bench_core" "$DRIVERS" | tee "$OUT/bench_core.txt"

echo "==> starting server"
start_server "$OUT/server.log"

if [[ "${PERF:-0}" == "1" ]] && command -v perf >/dev/null; then
  echo "==> recording CPU profile for 20 s (after warm-up)"
  ( sleep 15; perf record -F 199 -g -p "$SERVER" -o "$OUT/perf.data" -- sleep 20 >/dev/null 2>&1 ) &
fi

echo "==> load: $DRIVERS drivers, $RIDERS riders, $RATE trips/s, ${DURATION}s"
"$BUILD/uberlite_sim" --drivers "$DRIVERS" --riders "$RIDERS" --trip-rate "$RATE" --duration "$DURATION" \
  --threads "$SIM_THREADS" --report "$OUT/sim_report.json" | tee "$OUT/sim.txt"

curl -s -m 5 localhost:8080/metrics > "$OUT/metrics.prom"
curl -s -m 5 localhost:8080/v1/stats > "$OUT/server_stats.json"
ps -o rss=,pcpu= -p "$SERVER" | awk '{printf "server RSS %.1f MB, CPU %s%%\n", $1/1024, $2}' | tee "$OUT/resources.txt"

echo "==> invariants"
PGPASSWORD=uberlite psql -h 127.0.0.1 -U uberlite -d uberlite -q -f scripts/check_invariants.sql > "$OUT/invariants.txt"
sed -n "/summary/,\$p" "$OUT/invariants.txt"

echo "==> trace archive"
kill -INT "$SERVER"; wait "$SERVER" 2>/dev/null
"$BUILD/trace_reader" data/traces | tail -2 | tee "$OUT/trace.txt"

if [[ -f "$OUT/perf.data" ]]; then
  perf report -i "$OUT/perf.data" --stdio --no-children 2>/dev/null | head -60 > "$OUT/perf_top.txt"
  echo "profile: $OUT/perf_top.txt (for a flame graph: see README)"
fi
echo "==> results saved in $OUT"
