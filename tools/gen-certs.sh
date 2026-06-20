#!/usr/bin/env bash
# Generate a minimal PKI: a CA, a server cert and an agent cert (mTLS).
set -euo pipefail

DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/certs"
mkdir -p "$DIR"
cd "$DIR"

if [[ -f ca.crt ]]; then
  echo "certs/ already populated; remove the directory to regenerate."
  exit 0
fi

# CA
openssl genrsa -out ca.key 4096
openssl req -x509 -new -key ca.key -sha256 -days 3650 \
  -subj "/CN=mobproxy-CA" -out ca.crt

gen_cert() {
  local name="$1" cn="$2"
  openssl genrsa -out "${name}.key" 4096
  openssl req -new -key "${name}.key" -subj "/CN=${cn}" -out "${name}.csr"
  openssl x509 -req -in "${name}.csr" -CA ca.crt -CAkey ca.key \
    -CAcreateserial -out "${name}.crt" -days 3650 -sha256
  rm -f "${name}.csr"
}

gen_cert server mobproxy-server
gen_cert agent  mobproxy-agent

# The tunneld container runs as UID 10001 and must be able to read the .key
# files. Mode 0644 (single-tenant). For multi-tenant:
#   sudo chown -R :10001 certs/ && chmod 640 certs/*
chmod 644 ./*.crt ./*.key

echo "Generated:"
ls -la "$DIR"
