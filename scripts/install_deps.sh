#!/usr/bin/env bash
# Installs everything needed to build and run Uber-lite on Ubuntu 24.04 or newer
# (tested on 24.04; adapts to 26.04 "resolute", which ships a newer PostgreSQL).
set -euo pipefail

sudo apt-get update

# PostgreSQL's major version differs per Ubuntu release (16 on 24.04, newer on 26.04),
# so ask apt which version the default "postgresql" package points to.
PGV=$(apt-cache depends postgresql 2>/dev/null | grep -oE 'postgresql-[0-9]+' | head -1 | cut -d- -f2)
if [[ -z "${PGV}" ]]; then
  echo "could not detect the PostgreSQL version from apt" >&2
  exit 1
fi
echo "==> using PostgreSQL ${PGV}"

sudo DEBIAN_FRONTEND=noninteractive apt-get install -y \
  build-essential cmake pkg-config git curl gdb \
  libdrogon-dev libjsoncpp-dev uuid-dev zlib1g-dev libssl-dev libbrotli-dev libc-ares-dev \
  libpq-dev libhiredis-dev libsqlite3-dev libmariadb-dev libmariadb-dev-compat libyaml-cpp-dev libboost-dev \
  libh3-dev liburing-dev liblz4-dev libgtest-dev \
  "postgresql-${PGV}" "postgresql-${PGV}-postgis-3" redis-server python3

# Road graph builder (tools/build_road_graph, reads OpenStreetMap extracts) and the
# TLS proxy (scripts/tls_proxy.sh). Both optional for the core server.
sudo DEBIAN_FRONTEND=noninteractive apt-get install -y \
  libosmium2-dev libprotozero-dev libbz2-dev libexpat1-dev nginx-core libnginx-mod-stream ||
  echo "note: road-graph tool / nginx not installed (optional)"
# The proxy runs as your user on high ports: the system nginx service isn't needed.
sudo systemctl disable --now nginx 2>/dev/null || true

# `perf` for flame graphs (kernel-specific package; ok if it fails)
sudo apt-get install -y linux-tools-common "linux-tools-$(uname -r)" 2>/dev/null ||
  echo "note: perf not installed for this kernel (optional)"

echo
echo "Done. Next: ./scripts/setup_db.sh, then build (see README)."
