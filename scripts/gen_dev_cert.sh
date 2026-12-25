#!/usr/bin/env bash
# Creates a private certificate authority and a server certificate for local TLS.
#
#   ./scripts/gen_dev_cert.sh          -> certs/ca.crt, certs/server.crt, certs/server.key
#
# The server certificate is valid for localhost and 127.0.0.1 (add more names with
# EXTRA_SAN="DNS:myhost,IP:10.0.0.5"). Clients trust it by trusting certs/ca.crt:
#   curl --cacert certs/ca.crt https://localhost:8443/health
#   SSL_CERT_FILE=certs/ca.crt ./build/uberlite_sim --tls on --port 8443 ...
# In production you'd use a real certificate (e.g. Let's Encrypt) instead.
set -euo pipefail
cd "$(dirname "$0")/.."
mkdir -p certs
cd certs
if [[ -f server.crt && "${FORCE:-0}" != 1 ]]; then echo "certs/server.crt exists (FORCE=1 to recreate)"; exit 0; fi
SAN="DNS:localhost,IP:127.0.0.1${EXTRA_SAN:+,$EXTRA_SAN}"

openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes -days 825 \
  -keyout ca.key -out ca.crt -subj "/CN=uber-lite dev CA" \
  -addext "basicConstraints=critical,CA:TRUE" -addext "keyUsage=critical,keyCertSign,cRLSign" 2>/dev/null
openssl req -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes \
  -keyout server.key -out server.csr -subj "/CN=localhost" 2>/dev/null
openssl x509 -req -in server.csr -CA ca.crt -CAkey ca.key -CAcreateserial -days 825 -out server.crt \
  -extfile <(printf "subjectAltName=%s\nextendedKeyUsage=serverAuth\nkeyUsage=critical,digitalSignature\n" "$SAN") 2>/dev/null
rm -f server.csr ca.srl
chmod 600 ca.key server.key
echo "created certs/ca.crt and certs/server.{crt,key} for $SAN"
openssl verify -CAfile ca.crt server.crt
