#!/usr/bin/env bash
# Update an already-installed iOS proxy: recompile agentd with the latest code,
# install/update the AirplaneToggle tweak, and refresh the rotation script.
#
# Faster than install-ios.sh (does not redo the certs or the plist).
#
# Usage: ./ios/update-ios.sh <iphone-ip> [ssh-port]
#   e.g. ./ios/update-ios.sh localhost 2222
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
IPHONE_IP="${1:-}"
SSH_PORT="${2:-22}"

if [[ -z "$IPHONE_IP" ]]; then
  echo "Usage: $0 <iphone-ip> [ssh-port]" >&2
  exit 2
fi

SSH="ssh -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -p $SSH_PORT root@$IPHONE_IP"
SCP="scp -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -P $SSH_PORT"

echo "[1/5] ellekit (tweak dependency)..."
$SSH "apt-get install -y -qq ellekit 2>&1 | tail -2"

echo "[2/5] copy + recompile agentd..."
$SSH "mkdir -p /var/jb/etc/mobproxy/{agent,common}"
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
$SSH "cd /var/jb/etc/mobproxy && \
  clang -O2 -Wall -Wextra -Wno-unused-parameter \
    -I/var/jb/usr/include -L/var/jb/usr/lib -Wl,-rpath,/var/jb/usr/lib \
    -framework IOKit -framework CoreFoundation \
    agent/main.c common/frame.c common/tls.c common/iobuf.c common/mux.c \
    -lssl -lcrypto -lpthread -o /var/jb/usr/bin/agentd && \
  ldid -S /var/jb/usr/bin/agentd && chmod 755 /var/jb/usr/bin/agentd && echo 'agentd recompiled'"

echo "[3/5] tweak AirplaneToggle..."
AIRPLANE_DEB="$(ls -t "$ROOT/ios/airplane-tweak/packages/"*.deb 2>/dev/null | head -1 || true)"
if [[ -n "$AIRPLANE_DEB" ]]; then
  $SCP "$AIRPLANE_DEB" "root@$IPHONE_IP:/var/jb/tmp/airplane-tweak.deb"
  $SSH "dpkg -i /var/jb/tmp/airplane-tweak.deb 2>&1 | tail -2; dpkg --configure com.mobproxy.airplanetoggle 2>/dev/null; echo 'tweak ok'"
else
  echo "[!] .deb not found (cd ios/airplane-tweak && make package)" >&2
fi

echo "[4/5] rotation script (airplane mode)..."
$SCP "$ROOT/ios/rotate.sh" "root@$IPHONE_IP:/var/jb/usr/bin/mobproxy-rotate.sh"
$SSH "chmod 755 /var/jb/usr/bin/mobproxy-rotate.sh"

echo "[5/5] respring + ensure MP_SHELL is in the plist..."
# Warn if MP_SHELL is missing from the existing plist.
$SSH "/var/jb/usr/bin/plutil -key 2>/dev/null; \
  grep -q MP_SHELL /var/jb/Library/LaunchDaemons/com.mobproxy.agent.plist || \
  echo '[!] MP_SHELL missing from plist - re-run install-ios.sh to regenerate it'; \
  killall -9 SpringBoard 2>/dev/null; sleep 3; \
  killall agentd 2>/dev/null; sleep 1; \
  launchctl unload /var/jb/Library/LaunchDaemons/com.mobproxy.agent.plist 2>/dev/null; \
  launchctl load /var/jb/Library/LaunchDaemons/com.mobproxy.agent.plist; \
  sleep 2; tail -3 /var/jb/tmp/agentd.log"

echo
echo "==> Update done. Test rotation:"
echo "  curl -s \"http://127.0.0.1:<ADMIN_PORT>/api/rotate?token=<TOKEN>\""
