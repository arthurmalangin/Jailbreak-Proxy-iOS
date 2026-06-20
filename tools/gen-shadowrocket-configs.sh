#!/usr/bin/env bash
# Generate one Shadowrocket .conf per proxy and drop them into the public web
# root (served over HTTPS) for download via "Download from URL".
#
# Each config:
#   - defines the SOCKS5 proxy (host/port/user/pass)
#   - routes all traffic through the proxy (FINAL)
#   - rejects UDP (SOCKS5 is TCP-only) so apps fall back to TCP
#
# Resulting URLs: https://proxy.example.com/sr/<name>.conf
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CONF="$ROOT/proxies.conf"
ENV_FILE="$ROOT/.env"
WEBROOT="${WEBROOT:-/var/www/html/sr}"      # HTTPS-served web root
PUBLIC_HOST="${PUBLIC_HOST:-YOUR_VPS_IP}"   # public VPS IP (or domain)
DOMAIN="${DOMAIN:-proxy.example.com}"

[[ -f "$CONF" ]] || { echo "ERROR: $CONF missing" >&2; exit 1; }
[[ -f "$ENV_FILE" ]] || { echo "ERROR: $ENV_FILE missing" >&2; exit 1; }

mkdir -p "$WEBROOT"

echo "=== Generated Shadowrocket configs ==="
while IFS= read -r line; do
  line="${line%%#*}"
  line="$(echo "$line" | xargs)"
  [[ -z "$line" ]] && continue
  read -r name socks_port agent_port admin_port <<< "$line"
  NAME_UPPER="$(echo "$name" | tr '[:lower:]' '[:upper:]' | tr '-' '_')"

  user="$(grep "^MP_SOCKS_USER_${NAME_UPPER}=" "$ENV_FILE" | cut -d= -f2)"
  pass="$(grep "^MP_SOCKS_PASS_${NAME_UPPER}=" "$ENV_FILE" | cut -d= -f2)"

  cat > "$WEBROOT/${name}.conf" <<EOF
#!MANAGED-CONFIG https://${DOMAIN}/sr/${name}.conf interval=86400 strict=false
# ${name}
# SOCKS5 ${PUBLIC_HOST}:${socks_port}

[General]
bypass-system = true
dns-server = 8.8.8.8, 1.1.1.1
ipv6 = false
udp-policy-not-supported-behaviour = REJECT
skip-proxy = 192.168.0.0/16, 10.0.0.0/8, 172.16.0.0/12, localhost, *.local, captive.apple.com, ${PUBLIC_HOST}

[Proxy]
proxy-${name} = socks5, ${PUBLIC_HOST}, ${socks_port}, ${user}, ${pass}

[Rule]
# Keep the VPS itself DIRECT, otherwise a proxy rotation would cut your own
# control channel (SSH/admin) to the VPS.
IP-CIDR,${PUBLIC_HOST}/32,DIRECT,no-resolve
# SOCKS5 carries TCP only: reject UDP/443 so apps fall back to TCP.
AND,((PROTOCOL,UDP),(DST-PORT,443)),REJECT-NO-DROP
FINAL,proxy-${name}

[Host]
EOF

  echo "  ${name}  ->  https://${DOMAIN}/sr/${name}.conf"
done < "$CONF"

echo
echo "Web permissions:"
chmod 644 "$WEBROOT"/*.conf
ls -la "$WEBROOT"
