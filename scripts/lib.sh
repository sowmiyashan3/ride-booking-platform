# Shared helpers for the benchmark scripts (source this file).

# Stop any running server/simulator and wait until port 8080 is really free.
stop_everything() {
  pkill -x uberlite_sim 2>/dev/null
  pkill -x uberlite_server 2>/dev/null
  for _ in $(seq 1 50); do
    pgrep -x uberlite_server >/dev/null || break
    sleep 0.2
  done
  if pgrep -x uberlite_server >/dev/null; then
    echo "    an old server did not stop in 10 s; killing it"
    pkill -9 -x uberlite_server 2>/dev/null; sleep 1
  fi
  # Is anything still listening on 8080? (bash built-in TCP probe: no extra tools needed)
  if (exec 3<>/dev/tcp/127.0.0.1/8080) 2>/dev/null; then
    echo "!! another program is using port 8080, so the server can't start."
    echo "   Find it with:  sudo lsof -i :8080   (or: sudo ss -ltnp | grep 8080), stop it, then run this script again."
    exit 1
  fi
}

# Start the server in the background and wait (max 15 s) until it reports ready.
# Sets SERVER to its PID.
start_server() {
  local log=$1
  "$BUILD/uberlite_server" "${CONFIG:-config/config.json}" > "$log" 2>&1 &
  SERVER=$!
  for _ in $(seq 1 75); do
    curl -sf -m 1 localhost:8080/health 2>/dev/null | grep -q '"ready":true' && return 0
    kill -0 "$SERVER" 2>/dev/null || { echo "!! server exited during startup; last log lines:"; tail -5 "$log"; exit 1; }
    sleep 0.2
  done
  echo "!! server not ready after 15 s; last log lines:"; tail -5 "$log"; exit 1
}
