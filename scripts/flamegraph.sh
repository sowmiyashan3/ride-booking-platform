#!/usr/bin/env bash
# CPU profile under load: where does the server's CPU time go?
#
#   ./scripts/flamegraph.sh                       # 10,000 drivers x 10 Hz = 100k pings/s
#   DRIVERS=5000 PING_HZ=2 ./scripts/flamegraph.sh
#   CALLGRAPH=dwarf ./scripts/flamegraph.sh       # deeper stacks through libraries (big file)
#
# Output (results/flame-<timestamp>/):
#   flame.svg        open in a browser: the wider a bar, the more CPU that code path uses
#   by_thread.txt    CPU split by thread (ul-shard-*, ul-match-*, Drogon IO threads, ...)
#   by_component.txt CPU split by component (kernel network, Drogon, our code, libc, ...)
#   top_functions.txt hottest individual functions
set -uo pipefail
cd "$(dirname "$0")/.."
source scripts/lib.sh

BUILD=${BUILD:-build}
DRIVERS=${DRIVERS:-10000}
RIDERS=${RIDERS:-2000}
PING_HZ=${PING_HZ:-10}
RATE=${RATE:-40}
SECONDS_TO_RECORD=${SECONDS_TO_RECORD:-20}
FREQ=${FREQ:-199}
CALLGRAPH=${CALLGRAPH:-fp}   # fp = frame pointers (our code is built with them); dwarf = slower, deeper
OUT="results/flame-$(date +%Y%m%d-%H%M%S)"
mkdir -p "$OUT"
ulimit -n 1048576 2>/dev/null || ulimit -n 65536 2>/dev/null || true

# Ubuntu's /usr/bin/perf is a wrapper that refuses to run if no linux-tools package
# matches the exact running kernel; the real binaries still work, so fall back to them.
PERF=""
for cand in "$(command -v perf)" /usr/lib/linux-tools/*/perf; do
  [[ -n "$cand" && -x "$cand" ]] && "$cand" --version >/dev/null 2>&1 && { PERF=$cand; break; }
done
if [[ -z "$PERF" ]]; then
  echo "perf not found. Install it:  sudo apt-get install linux-tools-common linux-tools-\$(uname -r)"
  exit 1
fi
FG=${FLAMEGRAPH_DIR:-$HOME/.cache/FlameGraph}
if [[ ! -x "$FG/flamegraph.pl" ]]; then
  echo "==> downloading Brendan Gregg's FlameGraph scripts to $FG"
  git clone --depth 1 https://github.com/brendangregg/FlameGraph "$FG" >/dev/null 2>&1 || { echo "git clone failed"; exit 1; }
fi

echo "==> stopping old servers"
stop_everything
echo "==> resetting database"
./scripts/setup_db.sh --reset >/dev/null || exit 1
echo "==> starting server"
start_server "$OUT/server.log"

echo "==> load: $DRIVERS drivers x $PING_HZ Hz = $((DRIVERS * PING_HZ)) pings/s, $RATE trips/s"
"$BUILD/uberlite_sim" --drivers "$DRIVERS" --riders "$RIDERS" --trip-rate "$RATE" --ping-hz "$PING_HZ" \
  --duration $((SECONDS_TO_RECORD + 25)) --drain 5 --report "$OUT/sim_report.json" > "$OUT/sim.txt" 2>&1 &
SIM=$!
sleep 15   # connections up, steady state

echo "==> recording ${SECONDS_TO_RECORD}s of CPU samples at ${FREQ} Hz (needs sudo)"
# cpu-clock works everywhere (laptops and VMs); on bare metal you could use -e cycles.
sudo "$PERF" record -e cpu-clock -F "$FREQ" --call-graph "$CALLGRAPH" -p "$SERVER" -o "$OUT/perf.data" \
  -- sleep "$SECONDS_TO_RECORD" 2> "$OUT/perf_record.log"
sudo chown "$(id -u):$(id -g)" "$OUT/perf.data"

wait "$SIM"
kill -INT "$SERVER" 2>/dev/null; wait "$SERVER" 2>/dev/null

echo "==> building reports"
"$PERF" script -i "$OUT/perf.data" 2>/dev/null > "$OUT/perf.script"
"$FG/stackcollapse-perf.pl" "$OUT/perf.script" > "$OUT/folded.txt"
"$FG/flamegraph.pl" --title "uber-lite: $((DRIVERS * PING_HZ)) pings/s, $RATE trips/s" --width 1600 \
  "$OUT/folded.txt" > "$OUT/flame.svg"
"$PERF" report -i "$OUT/perf.data" --stdio --no-children --sort comm 2>/dev/null | grep -E "^ +[0-9]" > "$OUT/by_thread.txt"
"$PERF" report -i "$OUT/perf.data" --stdio --no-children --sort dso,symbol --percent-limit 0.5 2>/dev/null \
  | grep -E "^ +[0-9]" > "$OUT/top_functions.txt"
"$PERF" report -i "$OUT/perf.data" --stdio --no-children --sort dso 2>/dev/null | grep -E "^ +[0-9]" > "$OUT/by_dso.txt"
rm -f "$OUT/perf.script"

python3 - "$OUT" <<'PY' | tee "$OUT/by_component.txt"
import re, sys, collections
out = sys.argv[1]
groups = collections.Counter()
def group(dso):
    d = dso.lower()
    if "kernel" in d or d.startswith("[k"): return "kernel (network stack, syscalls, scheduler)"
    if "uberlite_server" in d: return "our code (uberlite_server)"
    if "drogon" in d or "trantor" in d: return "Drogon/trantor (HTTP + WebSocket framework)"
    if "libc" in d or "libstdc++" in d or "ld-linux" in d: return "libc / libstdc++ (malloc, memcpy, strings)"
    if "jsoncpp" in d: return "jsoncpp (JSON)"
    if "h3" in d: return "H3 (hexagons)"
    if "uring" in d or "lz4" in d: return "io_uring / LZ4"
    if "pq" in d or "hiredis" in d or "ssl" in d or "crypto" in d: return "Postgres / Redis clients"
    return "other: " + dso
for line in open(out + "/by_dso.txt"):
    m = re.match(r"\s+([\d.]+)%\s+(\S+)", line)
    if m: groups[group(m.group(2))] += float(m.group(1))
print("CPU by component:")
for g, pct in groups.most_common():
    print(f"  {pct:5.1f}%  {g}")
print("\nCPU by thread (top 12):")
threads = [l.strip() for l in open(out + "/by_thread.txt") if "%" in l]
for line in threads[:12]:
    print("  " + line)
PY
echo
echo "==> done. Open the flame graph:  xdg-open $OUT/flame.svg"
