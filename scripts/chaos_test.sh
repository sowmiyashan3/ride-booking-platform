#!/usr/bin/env bash
# Crash test: kill -9 the server in the middle of a load run, restart it, and
# verify that no trip was corrupted, lost or double-booked.
#
#   ./scripts/chaos_test.sh            # defaults: 2000 drivers, kill at t=25s
#   DRIVERS=5000 KILL_AT=30 ./scripts/chaos_test.sh
set -uo pipefail
cd "$(dirname "$0")/.."

BUILD=${BUILD:-build}
CONFIG=${CONFIG:-config/config.json}
DRIVERS=${DRIVERS:-2000}
RIDERS=${RIDERS:-1000}
RATE=${RATE:-20}
DURATION=${DURATION:-60}
KILL_AT=${KILL_AT:-25}
DOWN_FOR=${DOWN_FOR:-3}
export PGPASSWORD=${PGPASSWORD:-uberlite}
PSQL="psql -h ${PGHOST:-127.0.0.1} -U uberlite -d uberlite -q"

start_server() {
  "$BUILD/uberlite_server" "$CONFIG" >>/tmp/uberlite_chaos_server.log 2>&1 &
  SERVER_PID=$!
  for _ in $(seq 1 50); do
    curl -sf -m 1 localhost:8080/health | grep -q '"ready":true' && return 0
    sleep 0.2
  done
  echo "server did not become ready"; return 1
}

: > /tmp/uberlite_chaos_server.log
pkill -x uberlite_sim 2>/dev/null; pkill -x uberlite_server 2>/dev/null; sleep 2
echo "==> starting server"
start_server || exit 1

echo "==> starting simulator ($DRIVERS drivers, $RATE trips/s, ${DURATION}s)"
"$BUILD/uberlite_sim" --drivers "$DRIVERS" --riders "$RIDERS" --trip-rate "$RATE" \
  --duration "$DURATION" --drain 60 --report /tmp/uberlite_chaos_report.json > /tmp/uberlite_chaos_sim.log 2>&1 &
SIM_PID=$!

sleep "$KILL_AT"
ACTIVE=$($PSQL -tAc "SELECT count(*) FROM trips WHERE state IN ('REQUESTED','MATCHED','DRIVER_ARRIVED','IN_PROGRESS')")
echo "==> kill -9 server (pid $SERVER_PID) with $ACTIVE trips in flight"
kill -9 "$SERVER_PID"
sleep "$DOWN_FOR"

echo "==> restarting server"
T0=$(date +%s%N)
start_server || exit 1
T1=$(date +%s%N)
echo "    back up and ready in $(( (T1 - T0) / 1000000 )) ms"
grep "recovery done" /tmp/uberlite_chaos_server.log | tail -1 | sed 's/.*INFO  /    /; s/ - recovery.cpp.*//'

echo "==> waiting for simulator to finish"
wait "$SIM_PID"
grep -E "matched/completed|DOUBLE|reconnects|resumed|mid-trip|idempotent" /tmp/uberlite_chaos_sim.log

echo "==> checking database invariants (every check must print no rows)"
$PSQL -f scripts/check_invariants.sql

echo "==> verifying the GPS trace archive (a torn last block from the kill is expected and detected)"
"$BUILD/trace_reader" "$(grep -o '"trace_dir": *"[^"]*"' "$CONFIG" | cut -d'"' -f4)" | tail -3

kill -INT "$SERVER_PID" 2>/dev/null
wait "$SERVER_PID" 2>/dev/null
echo "==> done. server log: /tmp/uberlite_chaos_server.log, sim log: /tmp/uberlite_chaos_sim.log"
