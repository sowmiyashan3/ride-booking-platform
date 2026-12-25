#!/usr/bin/env bash
# nginx in front of the server for HTTPS and wss (start / stop), needed because Ubuntu's Drogon has no TLS
set -euo pipefail
cd "$(dirname "$0")/.."
ROOT=$(pwd)
DIR="$ROOT/data/nginx"
NODES=${NODES:-8080}
mkdir -p "$DIR/logs" "$DIR/tmp"

stop() {
  if [[ -f "$DIR/nginx.pid" ]]; then
    nginx -p "$DIR" -c "$DIR/nginx.conf" -s quit 2>/dev/null || true
    sleep 0.5
  fi
  rm -f "$DIR/nginx.pid"
}

if [[ "${1:-}" == "stop" ]]; then stop; echo "tls proxy stopped"; exit 0; fi
[[ -f certs/server.crt ]] || ./scripts/gen_dev_cert.sh
stop

MOD=""
for m in /usr/lib/nginx/modules/ngx_stream_module.so /usr/share/nginx/modules/ngx_stream_module.so; do
  [[ -f "$m" ]] && MOD="load_module $m;" && break
done

{
  echo "$MOD"
  cat <<CONF
worker_processes auto;
worker_rlimit_nofile 200000;
pid $DIR/nginx.pid;
error_log $DIR/logs/error.log warn;
events { worker_connections 65536; }

http {
  access_log off;
  client_body_temp_path $DIR/tmp/body;
  proxy_temp_path $DIR/tmp/proxy;
  fastcgi_temp_path $DIR/tmp/fcgi;
  uwsgi_temp_path $DIR/tmp/uwsgi;
  scgi_temp_path $DIR/tmp/scgi;
  map \$http_upgrade \$connection_upgrade { default upgrade; '' close; }

  ssl_certificate     $ROOT/certs/server.crt;
  ssl_certificate_key $ROOT/certs/server.key;
  ssl_protocols TLSv1.2 TLSv1.3;
  ssl_prefer_server_ciphers off;
  ssl_session_cache shared:ul_tls:10m;
  ssl_session_timeout 1h;
CONF
  i=0
  for port in $NODES; do
    cat <<CONF
  upstream ul_node_$i { server 127.0.0.1:$port; keepalive 64; }
  server {
    listen $((8443 + i)) ssl;
    add_header Strict-Transport-Security "max-age=31536000" always;
    location / {
      proxy_pass http://ul_node_$i;
      proxy_http_version 1.1;
      proxy_set_header Upgrade \$http_upgrade;
      proxy_set_header Connection \$connection_upgrade;
      proxy_set_header Host \$host;
      proxy_set_header X-Forwarded-For \$proxy_add_x_forwarded_for;
      proxy_set_header X-Forwarded-Proto https;
      proxy_read_timeout 1h;
      proxy_send_timeout 1h;
      proxy_buffering off;
    }
  }
CONF
    if [[ "${BENCH:-0}" == 1 ]]; then
      cat <<CONF
  server {
    listen $((8088 + i));
    location / {
      proxy_pass http://ul_node_$i;
      proxy_http_version 1.1;
      proxy_set_header Upgrade \$http_upgrade;
      proxy_set_header Connection \$connection_upgrade;
      proxy_read_timeout 1h;
      proxy_buffering off;
    }
  }
CONF
    fi
    i=$((i + 1))
  done
  echo "}"
  if [[ "${BENCH:-0}" == 1 ]]; then
    echo "stream {"
    i=0
    for port in $NODES; do
      cat <<CONF
  server { listen $((9443 + i)); proxy_pass 127.0.0.1:$((8443 + i)); proxy_ssl on;
           proxy_ssl_verify on; proxy_ssl_trusted_certificate $ROOT/certs/ca.crt; proxy_ssl_name localhost;
           proxy_ssl_session_reuse on; }
  server { listen $((9080 + i)); proxy_pass 127.0.0.1:$((8088 + i)); }
CONF
      i=$((i + 1))
    done
    echo "}"
  fi
} > "$DIR/nginx.conf"

nginx -p "$DIR" -c "$DIR/nginx.conf" -t -q
nginx -p "$DIR" -c "$DIR/nginx.conf"
i=0
for port in $NODES; do echo "https://localhost:$((8443 + i))  ->  http://127.0.0.1:$port"; i=$((i + 1)); done
echo "try: curl --cacert certs/ca.crt https://localhost:8443/health"
