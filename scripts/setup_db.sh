#!/usr/bin/env bash
# Creates the uberlite database + user on a local PostgreSQL and applies migrations.
#   ./scripts/setup_db.sh          # create (idempotent)
#   ./scripts/setup_db.sh --reset  # also wipe all trips/quotes (fresh benchmark)
set -euo pipefail
cd "$(dirname "$0")/.."

export PGPASSWORD=uberlite
PSQL="psql -h 127.0.0.1 -U uberlite -d uberlite -v ON_ERROR_STOP=1 -q"

sudo service postgresql start >/dev/null 2>&1 || true
sudo service redis-server start >/dev/null 2>&1 || true

sudo -u postgres psql -qtc "SELECT 1 FROM pg_roles WHERE rolname='uberlite'" | grep -q 1 ||
  sudo -u postgres psql -qc "CREATE USER uberlite WITH PASSWORD 'uberlite';"
sudo -u postgres psql -qtc "SELECT 1 FROM pg_database WHERE datname='uberlite'" | grep -q 1 ||
  sudo -u postgres psql -qc "CREATE DATABASE uberlite OWNER uberlite;"
# extensions need superuser once
sudo -u postgres psql -d uberlite -qc "CREATE EXTENSION IF NOT EXISTS postgis; CREATE EXTENSION IF NOT EXISTS pgcrypto;"

for f in migrations/*.sql; do
  echo "applying $f"
  $PSQL -f "$f" 2>&1 | grep -v "already exists" || true
done

if [[ "${1:-}" == "--reset" ]]; then
  echo "resetting trips, quotes and cached positions"
  if ! $PSQL -c "SET lock_timeout = '5s'; TRUNCATE trip_events, trips, fare_quotes, refresh_tokens RESTART IDENTITY CASCADE;"; then
    echo "!! could not reset the database within 5 s: another program is using it." >&2
    echo "   Stop running servers/simulators (pkill -x uberlite_server) and close open psql sessions, then retry." >&2
    exit 1
  fi
  redis-cli DEL ul:driver_pos ul:revoked_jti ul:revoked_sub ul:revocation_version >/dev/null || true
  rm -rf data/traces
fi

$PSQL -tAc "SELECT 'drivers seeded: ' || count(*) FROM drivers"
