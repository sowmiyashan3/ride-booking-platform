#!/usr/bin/env bash
# Soak test: run a steady, realistic load for a long time and record, once a minute,
# the server's memory, CPU and latency. Anything that slowly gets worse (a memory
# leak, a growing queue, latency drift) shows up as a trend in soak.csv.
#
#   ./scripts/soak_test.sh                          # 120 min, 5000 drivers @ 6 Hz = 30k pings/s
#   MINUTES=30 ./scripts/soak_test.sh               # shorter
#   MINUTES=240 DRIVERS=10000 PING_HZ=3 ./scripts/soak_test.sh
#
# Output: results/soak-<timestamp>/soak.csv, summary.txt, sim.txt, server.log, invariants.txt
set -uo pipefail
cd "$(dirname "$0")/.."
source scripts/lib.sh

BUILD=${BUILD:-build}
MINUTES=${MINUTES:-120}
DRIVERS=${DRIVERS:-5000}
RIDERS=${RIDERS:-2000}
PING_HZ=${PING_HZ:-6}
RATE=${RATE:-20}
SIM_THREADS=${SIM_THREADS:-4}
OUT="results/soak-$(date +%Y%m%d-%H%M%S)"
mkdir -p "$OUT"
ulimit -n 1048576 2>/dev/null || ulimit -n 65536 2>/dev/null || true

echo "==> soak test: ${MINUTES} min, ${DRIVERS} drivers x ${PING_HZ} Hz = $((DRIVERS * PING_HZ)) pings/s, ${RATE} trips/s"
echo "    results: $OUT"
GB=$(python3 -c "print(round(${DRIVERS}*${PING_HZ}*${MINUTES}*60*7/1e9, 1))")
echo "    note: the GPS archive will use about ${GB} GB of disk in data/traces (delete it afterwards)"

echo "==> stopping old servers"
stop_everything
echo "==> resetting database"
./scripts/setup_db.sh --reset >/dev/null || exit 1
echo "==> starting server"
start_server "$OUT/server.log"

"$BUILD/uberlite_sim" --drivers "$DRIVERS" --riders "$RIDERS" --trip-rate "$RATE" --ping-hz "$PING_HZ" \
  --duration $((MINUTES * 60 + 60)) --threads "$SIM_THREADS" --report "$OUT/sim_report.json" > "$OUT/sim.txt" 2>&1 &
SIM=$!

# Let connections ramp up, then start each minute with fresh histograms.
sleep 30
curl -s -m 5 -XPOST localhost:8080/v1/stats/reset > /dev/null

echo "minute,rss_mb,cpu_pct,pings_per_s,pings_dropped,ping_p50_us,ping_p99_us,ping_p999_us,offer_p99_ms,db_p99_ms,trips_matched,trips_waiting,geo_queue,trace_queue,idem_cache,double_assign" > "$OUT/soak.csv"
CLK=$(getconf CLK_TCK)
prev_ticks=$(awk '{print $14+$15}' "/proc/$SERVER/stat")
# Start the counters from "now", not from server start (the warm-up isn't a sample).
read -r prev_pings prev_drop <<< "$(curl -s -m 5 localhost:8080/v1/stats | python3 -c 'import json,sys; c=json.load(sys.stdin)["counters"]; print(c["pings_applied"], c["pings_backpressure"])')"
for m in $(seq 1 "$MINUTES"); do
  sleep 60
  kill -0 "$SERVER" 2>/dev/null || { echo "!! server died at minute $m"; break; }
  ticks=$(awk '{print $14+$15}' "/proc/$SERVER/stat")
  rss=$(awk '/VmRSS/ {printf "%.1f", $2/1024}' "/proc/$SERVER/status")
  stats=$(curl -s -m 5 localhost:8080/v1/stats)
  curl -s -m 5 -XPOST localhost:8080/v1/stats/reset > /dev/null
  line=$(python3 - "$m" "$rss" "$ticks" "$prev_ticks" "$CLK" "$prev_pings" "$prev_drop" "$stats" <<'PY'
import json, sys
m, rss, t, pt, clk, pp, pd, raw = sys.argv[1:]
s = json.loads(raw); c = s["counters"]; L = s["latency"]; g = s["gauges"]
cpu = (int(t) - int(pt)) / int(clk) / 60 * 100
pings = c["pings_applied"]; drop = c["pings_backpressure"]
print(",".join(str(x) for x in [
    m, rss, round(cpu, 1), round((pings - int(pp)) / 60), drop - int(pd),
    L["ping_ingest_us"]["p50"], L["ping_ingest_us"]["p99"], L["ping_ingest_us"]["p999"],
    round(L["match_dispatch_us"]["p99"] / 1000, 2), round(L["db_transition_us"]["p99"] / 1000, 2),
    c["trips_matched"], int(g.get("trips_waiting", 0)), int(g.get("geo_queue_depth", 0)),
    int(g.get("trace_queue_depth", 0)), int(g.get("idem_cache_entries", 0)), c["double_assign_violations"]]))
print(pings, drop)
PY
)
  echo "$line" | head -1 >> "$OUT/soak.csv"
  read -r prev_pings prev_drop <<< "$(echo "$line" | tail -1)"
  prev_ticks=$ticks
  echo "  [min $m/$MINUTES] $(echo "$line" | head -1 | awk -F, '{printf "rss=%sMB cpu=%s%% pings/s=%s dropped=%s ping_p99=%sus offer_p99=%sms", $2,$3,$4,$5,$7,$9}')"
done

wait "$SIM"
PGPASSWORD=uberlite psql -h 127.0.0.1 -U uberlite -d uberlite -q -f scripts/check_invariants.sql > "$OUT/invariants.txt" 2>&1
kill -INT "$SERVER" 2>/dev/null; wait "$SERVER" 2>/dev/null

python3 - "$OUT" <<'PY' | tee "$OUT/summary.txt"
import csv, sys
rows = list(csv.DictReader(open(sys.argv[1] + "/soak.csv")))
if len(rows) < 2:
    print("not enough samples"); sys.exit()
f = lambda k: [float(r[k]) for r in rows]
n = max(1, len(rows) // 10)  # compare first 10% with last 10% (after warm-up)
def avg(v): return sum(v) / len(v)
rss, p99, offer = f("rss_mb"), f("ping_p99_us"), f("offer_p99_ms")
print(f"SOAK SUMMARY ({len(rows)} one-minute samples)")
print(f"  memory      first {avg(rss[:n]):.0f} MB -> last {avg(rss[-n:]):.0f} MB   (max {max(rss):.0f} MB)")
print(f"  ping p99    first {avg(p99[:n]):.0f} us -> last {avg(p99[-n:]):.0f} us   (worst minute {max(p99):.0f} us)")
print(f"  offer p99   first {avg(offer[:n]):.2f} ms -> last {avg(offer[-n:]):.2f} ms")
print(f"  pings/s     avg {avg(f('pings_per_s')):.0f}, dropped total {sum(f('pings_dropped')):.0f}")
print(f"  CPU         avg {avg(f('cpu_pct')):.0f}% of one core")
print(f"  double assignments: {rows[-1]['double_assign']}")
cache = f("idem_cache")
print(f"  idempotency cache  {cache[0]:.0f} -> {cache[-1]:.0f} entries (bounded at 100,000; ~0.6 KB each)")
# Judge leaks on the second half only, and subtract what the bounded cache added there.
half = len(rows) // 2
late_growth = rss[-1] - rss[half]
cache_mb = (cache[-1] - cache[half]) * 0.6 / 1024
unexplained = late_growth - cache_mb
print(f"  second-half growth {late_growth:.0f} MB, of which bounded cache ~{cache_mb:.0f} MB -> unexplained {unexplained:.0f} MB")
print("  verdict:", "no leak: memory is flat apart from bounded caches" if unexplained < 20 else "memory keeps growing: investigate")
PY
grep -A6 "summary" "$OUT/invariants.txt" | tail -5
echo "==> done: $OUT/soak.csv (open in a spreadsheet to plot), $OUT/summary.txt"
