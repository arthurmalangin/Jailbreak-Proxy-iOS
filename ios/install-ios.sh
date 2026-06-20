#!/usr/bin/env bash
# Install the agent on a jailbroken iPhone (palera1n rootless) over SSH.
#
# Usage:
#   ./ios/install-ios.sh <proxy-name> <iphone-ip> [ssh-port]
#
# <proxy-name> must match a line in proxies.conf.
# e.g.  ./ios/install-ios.sh iphone1 192.168.1.42
#       ./ios/install-ios.sh iphone2 localhost 2222
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PROXY_NAME="${1:-}"
IPHONE_IP="${2:-}"
SSH_PORT="${3:-22}"
ENV_FILE="$ROOT/.env"
CONF="$ROOT/proxies.conf"

if [[ -z "$PROXY_NAME" || -z "$IPHONE_IP" ]]; then
  echo "Usage: $0 <proxy-name> <iphone-ip> [ssh-port]" >&2
  echo "  Ex:  $0 iphone1 192.168.1.42" >&2
  echo "       $0 iphone2 localhost 2222" >&2
  echo "" >&2
  echo "Available proxies (proxies.conf):" >&2
  grep -v '^#' "$CONF" 2>/dev/null | grep -v '^$' | awk '{print "  "$1" (SOCKS5:"$2" agent:"$3")"}' >&2
  exit 2
fi

# Look up the proxy in proxies.conf
PROXY_LINE="$(grep -v '^#' "$CONF" | grep "^${PROXY_NAME} " || true)"
if [[ -z "$PROXY_LINE" ]]; then
  echo "ERROR: proxy '$PROXY_NAME' not found in proxies.conf" >&2; exit 1
fi
read -r _name SOCKS_PORT AGENT_PORT ADMIN_PORT <<< "$PROXY_LINE"
NAME_UPPER="$(echo "$PROXY_NAME" | tr '[:lower:]' '[:upper:]' | tr '-' '_')"

CERTS_DIR="$ROOT/certs-${PROXY_NAME}"
[[ -d "$CERTS_DIR" ]] || { echo "ERROR: $CERTS_DIR missing. Run ./tools/gen-proxy-infra.sh first." >&2; exit 1; }

[[ -f "$ENV_FILE" ]] || { echo "ERROR: .env missing. Run ./tools/gen-proxy-infra.sh first." >&2; exit 1; }
AGENT_TOKEN="$(grep "^MP_AGENT_TOKEN_${NAME_UPPER}=" "$ENV_FILE" | cut -d= -f2)"
[[ -n "$AGENT_TOKEN" ]] || { echo "ERROR: MP_AGENT_TOKEN_${NAME_UPPER} not found in .env" >&2; exit 1; }

SERVER_HOST_PUB="$(curl -s4 --max-time 5 https://api.ipify.org 2>/dev/null || hostname -I 2>/dev/null | awk '{print $1}')"
SERVER_PORT="$AGENT_PORT"

echo "[*] iPhone: $IPHONE_IP:$SSH_PORT"
echo "[*] VPS:    $SERVER_HOST_PUB:$SERVER_PORT"
echo "[*] Token:  ${AGENT_TOKEN:0:8}..."
echo

SSH="ssh -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -p $SSH_PORT root@$IPHONE_IP"
SCP="scp -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -P $SSH_PORT"

# 1) Test SSH
echo "[1/7] testing SSH..."
$SSH "echo 'SSH OK: \$(uname -m) — \$(sw_vers -productVersion 2>/dev/null || echo unknown)'" || {
  echo "ERROR: cannot SSH to root@$IPHONE_IP:$SSH_PORT" >&2
  echo "Tips: default password = alpine" >&2
  echo "      USB tunnel: iproxy 2222 22 && $0 localhost 2222" >&2
  exit 1
}

# 2) Install clang + openssl headers + ldid + ellekit (via Procursus apt)
echo "[2/8] installing build deps + ellekit..."
$SSH "apt-get update -qq 2>/dev/null; apt-get install -y -qq clang libssl-dev ldid ellekit 2>&1 | tail -5"

# 3) Copy the sources (same layout as the repo so the #includes resolve)
echo "[3/8] copying sources..."
$SSH "mkdir -p /var/jb/etc/mobproxy/{agent,common,certs}"
$SCP "$ROOT/agent/main.c"   "root@$IPHONE_IP:/var/jb/etc/mobproxy/agent/main.c"
$SCP "$ROOT/common/frame.c" "root@$IPHONE_IP:/var/jb/etc/mobproxy/common/frame.c"
$SCP "$ROOT/common/frame.h" "root@$IPHONE_IP:/var/jb/etc/mobproxy/common/frame.h"
$SCP "$ROOT/common/tls.c"   "root@$IPHONE_IP:/var/jb/etc/mobproxy/common/tls.c"
$SCP "$ROOT/common/tls.h"   "root@$IPHONE_IP:/var/jb/etc/mobproxy/common/tls.h"
$SCP "$ROOT/common/log.h"   "root@$IPHONE_IP:/var/jb/etc/mobproxy/common/log.h"
$SCP "$ROOT/common/iobuf.c" "root@$IPHONE_IP:/var/jb/etc/mobproxy/common/iobuf.c"
$SCP "$ROOT/common/iobuf.h" "root@$IPHONE_IP:/var/jb/etc/mobproxy/common/iobuf.h"
$SCP "$ROOT/common/mux.c"   "root@$IPHONE_IP:/var/jb/etc/mobproxy/common/mux.c"
$SCP "$ROOT/common/mux.h"   "root@$IPHONE_IP:/var/jb/etc/mobproxy/common/mux.h"

# 4) Copy the certs
echo "[4/8] copying certs..."
for f in ca.crt agent.crt agent.key; do
  [[ -f "$CERTS_DIR/$f" ]] || { echo "ERROR: $CERTS_DIR/$f missing" >&2; exit 1; }
  $SCP "$CERTS_DIR/$f" "root@$IPHONE_IP:/var/jb/etc/mobproxy/certs/$f"
done
$SSH "chmod 600 /var/jb/etc/mobproxy/certs/agent.key"

# 5) Compile on the device
echo "[5/8] compiling agentd on iPhone..."
$SSH "cd /var/jb/etc/mobproxy && \
  clang -O2 -Wall -Wextra -Wno-unused-parameter \
    -I/var/jb/usr/include \
    -L/var/jb/usr/lib \
    -Wl,-rpath,/var/jb/usr/lib \
    -framework IOKit -framework CoreFoundation \
    agent/main.c common/frame.c common/tls.c common/iobuf.c common/mux.c \
    -lssl -lcrypto -lpthread \
    -o /var/jb/usr/bin/agentd && \
  chmod 755 /var/jb/usr/bin/agentd && \
  ldid -S /var/jb/usr/bin/agentd && \
  echo 'OK: \$(file /var/jb/usr/bin/agentd | head -1)'"

# 5b) Install the AirplaneToggle tweak (airplane mode for IP rotation)
echo "[6/8] installing AirplaneToggle tweak..."
AIRPLANE_DEB="$(ls -t "$ROOT/ios/airplane-tweak/packages/"*.deb 2>/dev/null | head -1 || true)"
if [[ -z "$AIRPLANE_DEB" ]]; then
  echo "[!] AirplaneToggle .deb not found. Build it: (cd ios/airplane-tweak && make package)" >&2
  echo "    IP rotation will not work without this tweak." >&2
else
  $SCP "$AIRPLANE_DEB" "root@$IPHONE_IP:/var/jb/tmp/airplane-tweak.deb"
  # dpkg -i sometimes trips on the ellekit dependency already installed in
  # step 2; configure afterwards to be safe.
  $SSH "dpkg -i /var/jb/tmp/airplane-tweak.deb 2>&1 | tail -3; \
        dpkg --configure com.mobproxy.airplanetoggle 2>/dev/null; \
        echo 'airplane tweak installed'"
fi

# 6) Rotation script + daemon plist
echo "[7/8] installing rotate script + launchd plist..."
$SCP "$ROOT/ios/rotate.sh" "root@$IPHONE_IP:/var/jb/usr/bin/mobproxy-rotate.sh"
$SSH "chmod 755 /var/jb/usr/bin/mobproxy-rotate.sh"

PLIST_CONTENT=$(sed \
  -e "s|__SERVER_HOST__|$SERVER_HOST_PUB|g" \
  -e "s|__SERVER_PORT__|$SERVER_PORT|g" \
  -e "s|__AGENT_TOKEN__|$AGENT_TOKEN|g" \
  "$ROOT/ios/com.mobproxy.agent.plist")

echo "$PLIST_CONTENT" | $SSH "cat > /var/jb/Library/LaunchDaemons/com.mobproxy.agent.plist && \
  chown root:wheel /var/jb/Library/LaunchDaemons/com.mobproxy.agent.plist && \
  chmod 644 /var/jb/Library/LaunchDaemons/com.mobproxy.agent.plist"

# 7) Start. Respring to load the AirplaneToggle tweak into SpringBoard.
echo "[8/8] respring + starting service..."
$SSH "killall -9 SpringBoard 2>/dev/null; sleep 3"
$SSH "launchctl unload /var/jb/Library/LaunchDaemons/com.mobproxy.agent.plist 2>/dev/null; \
      killall agentd 2>/dev/null; sleep 1; \
      launchctl load /var/jb/Library/LaunchDaemons/com.mobproxy.agent.plist && \
      sleep 2 && \
      echo '--- process ---' && \
      ps aux | grep agentd | grep -v grep && \
      echo '--- logs ---' && \
      tail -5 /var/jb/tmp/agentd.log 2>/dev/null || echo '(no log yet)'"

cat <<EOF

==> Installation complete.

Checks:
  # Agent logs on the iPhone:
  $SSH 'tail -20 /var/jb/tmp/agentd.log'

  # On the VPS:
  docker compose logs --tail=5 tunneld
  # -> agent authenticated

  # Proxy test:
  curl --socks5-hostname "USER:PASS@VPS:1080" https://api.ipify.org

To reinstall after a code change:
  $0 $IPHONE_IP $SSH_PORT
EOF
