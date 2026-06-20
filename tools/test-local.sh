#!/usr/bin/env bash
# End-to-end local test for the mobproxy multiplexer.
#
# Launches tunneld + agentd locally plus a loopback origin server, then
# exercises the proxy to validate:
#   1. integrity     : large download is byte-exact
#   2. concurrency   : a big transfer never freezes a tiny concurrent request
#   3. slow client   : a rate-limited stream never stalls a fast one
#   4. ordering      : SOCKS reply precedes payload (server-speaks-first)
#   5. admin         : /status + /rotate
#   6. rotation      : recovers cleanly from a rotation under load
#
# Assumes `make` produced ./build/{tunneld,agentd}. Pure loopback (no internet).
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

PY=${PYTHON:-python3}
WORK=$(mktemp -d /tmp/mobproxy-test.XXXXXX)
PASS=0
FAIL=0

ORIGIN_PORT=18080
BANNER_PORT=18081
SOCKS_PORT=21080
AGENT_PORT=27000
ADMIN_PORT=27001
SOCKS="user:pass@127.0.0.1:${SOCKS_PORT}"

note()  { echo "[*] $*"; }
ok()    { echo "    PASS: $*"; PASS=$((PASS+1)); }
bad()   { echo "    FAIL: $*"; FAIL=$((FAIL+1)); }

PIDS=()
cleanup() {
  set +e
  for pid in "${PIDS[@]:-}"; do [[ -n "$pid" ]] && kill "$pid" 2>/dev/null; done
  wait 2>/dev/null
  rm -rf "$WORK"
}
trap cleanup EXIT

# ---- build prerequisites -------------------------------------------------
if [[ ! -x ./build/tunneld || ! -x ./build/agentd ]]; then
  note "building..."; make >/dev/null || { echo "build failed"; exit 1; }
fi
if [[ ! -f certs/ca.crt ]]; then ./tools/gen-certs.sh; fi

# ---- origin: threaded HTTP server + big random file ----------------------
BIG="$WORK/big.bin"
head -c 8388608 /dev/urandom > "$BIG"          # 8 MiB
echo "tiny-ok" > "$WORK/tiny.txt"
BIG_SHA=$(sha256sum "$BIG" | awk '{print $1}')

note "starting origin HTTP server on :${ORIGIN_PORT}..."
( cd "$WORK" && exec "$PY" -c '
import sys, http.server, socketserver
class H(http.server.SimpleHTTPRequestHandler):
    def log_message(self, *a): pass
class S(socketserver.ThreadingTCPServer):
    daemon_threads = True; allow_reuse_address = True
S(("127.0.0.1", int(sys.argv[1])), H).serve_forever()
' "$ORIGIN_PORT" ) >/dev/null 2>&1 &
PIDS+=($!)

note "starting banner server on :${BANNER_PORT} (server speaks first)..."
"$PY" -c '
import socket, threading, sys
port=int(sys.argv[1])
srv=socket.socket(); srv.setsockopt(socket.SOL_SOCKET,socket.SO_REUSEADDR,1)
srv.bind(("127.0.0.1",port)); srv.listen(16)
def handle(c):
    try:
        c.sendall(b"BANNER-OK\n"+b"X"*4096)  # send immediately, before any client byte
    finally:
        c.close()
while True:
    c,_=srv.accept(); threading.Thread(target=handle,args=(c,),daemon=True).start()
' "$BANNER_PORT" >/dev/null 2>&1 &
PIDS+=($!)

# ---- tunneld + agentd ----------------------------------------------------
export MP_CERT="$ROOT/certs/server.crt" MP_KEY="$ROOT/certs/server.key" MP_CA="$ROOT/certs/ca.crt"
export MP_AGENT_TOKEN="local-test-token" MP_ADMIN_TOKEN="local-admin"
export MP_SOCKS_USER=user MP_SOCKS_PASS=pass
export MP_AGENT_PORT=$AGENT_PORT MP_SOCKS_PORT=$SOCKS_PORT MP_ADMIN_PORT=$ADMIN_PORT

note "starting tunneld..."
./build/tunneld > "$WORK/tunneld.log" 2>&1 & TUNNELD_PID=$!; PIDS+=($TUNNELD_PID)
sleep 0.4

note "starting agentd..."
MP_SERVER_HOST=127.0.0.1 MP_SERVER_PORT=$AGENT_PORT \
MP_CERT="$ROOT/certs/agent.crt" MP_KEY="$ROOT/certs/agent.key" MP_CA="$ROOT/certs/ca.crt" \
MP_AGENT_TOKEN="local-test-token" MP_ROTATE_CMD='echo "1.2.3.4-fake-$(date +%s)"' \
./build/agentd > "$WORK/agentd.log" 2>&1 & AGENTD_PID=$!; PIDS+=($AGENTD_PID)

# wait for the agent to register
for _ in $(seq 1 40); do
  st=$(curl -s -H "X-Auth-Token: local-admin" "http://127.0.0.1:${ADMIN_PORT}/status")
  [[ "$st" == *'"agent_connected":true'* ]] && break
  sleep 0.25
done
note "admin status: $st"

dl() {  # url out -> sha or empty
  curl -s --max-time 60 --socks5-hostname "$SOCKS" "$1" -o "$2" \
    && sha256sum "$2" | awk '{print $1}'
}

# ---- test 1: integrity ---------------------------------------------------
note "test 1: large download integrity"
got=$(dl "http://127.0.0.1:${ORIGIN_PORT}/big.bin" "$WORK/dl1.bin")
[[ "$got" == "$BIG_SHA" ]] && ok "8 MiB download is byte-exact" \
                           || bad "integrity mismatch (got=$got want=$BIG_SHA)"

# ---- test 2: concurrent stream independence ------------------------------
note "test 2: concurrency (4 big downloads + 1 tiny in parallel)"
PARPIDS=()
for i in 1 2 3 4; do
  dl "http://127.0.0.1:${ORIGIN_PORT}/big.bin" "$WORK/par$i.bin" >"$WORK/par$i.sha" &
  PARPIDS+=($!)
done
sleep 0.2  # let the big transfers saturate the tunnel
t0=$(date +%s.%N)
tiny=$(curl -s --max-time 5 --socks5-hostname "$SOCKS" "http://127.0.0.1:${ORIGIN_PORT}/tiny.txt")
t1=$(date +%s.%N)
elapsed=$(awk "BEGIN{printf \"%.2f\", $t1-$t0}")
if [[ "$tiny" == "tiny-ok" ]] && awk "BEGIN{exit !($elapsed < 3.0)}"; then
  ok "tiny request stayed responsive (${elapsed}s) under heavy load"
else
  bad "tiny request blocked or failed (resp='$tiny' elapsed=${elapsed}s)"
fi
wait "${PARPIDS[@]}" 2>/dev/null
allok=1
for i in 1 2 3 4; do [[ "$(cat "$WORK/par$i.sha")" == "$BIG_SHA" ]] || allok=0; done
[[ $allok == 1 ]] && ok "all 4 parallel downloads byte-exact" || bad "a parallel download corrupted"

# ---- test 3: slow client does not stall a fast one -----------------------
note "test 3: slow (rate-limited) client must not stall a fast one"
curl -s --max-time 90 --limit-rate 100k --socks5-hostname "$SOCKS" \
  "http://127.0.0.1:${ORIGIN_PORT}/big.bin" -o "$WORK/slow.bin" & SLOW=$!
sleep 0.3
tf0=$(date +%s.%N)
fast=$(dl "http://127.0.0.1:${ORIGIN_PORT}/big.bin" "$WORK/fast.bin")
tf1=$(date +%s.%N)
fel=$(awk "BEGIN{printf \"%.2f\", $tf1-$tf0}")
# 8 MiB at >100k/s should finish in a few seconds even with the slow one running
if [[ "$fast" == "$BIG_SHA" ]] && awk "BEGIN{exit !($fel < 20.0)}"; then
  ok "fast download finished in ${fel}s despite a concurrent throttled stream"
else
  bad "fast download stalled by slow client (sha=$fast elapsed=${fel}s)"
fi
kill "$SLOW" 2>/dev/null; wait "$SLOW" 2>/dev/null

# ---- test 4: server-speaks-first ordering --------------------------------
note "test 4: OPEN_ACK precedes payload (banner server)"
banner=$("$PY" - "$SOCKS_PORT" "$BANNER_PORT" <<'PYEOF'
import socket, sys
socks_port=int(sys.argv[1]); target_port=int(sys.argv[2])
s=socket.create_connection(("127.0.0.1",socks_port),timeout=5)
s.sendall(bytes([5,1,2]))                       # ver, 1 method, user/pass
assert s.recv(2)==bytes([5,2])
s.sendall(bytes([1,4])+b"user"+bytes([4])+b"pass")
assert s.recv(2)==bytes([1,0])
# CONNECT 127.0.0.1:target_port
req=bytes([5,1,0,1])+bytes([127,0,0,1])+target_port.to_bytes(2,"big")
s.sendall(req)
rep=s.recv(10)
assert rep[1]==0, "socks connect failed rep=%r"%rep
data=b""
while True:
    chunk=s.recv(4096)
    if not chunk: break
    data+=chunk
sys.stdout.write("%d:%s"%(len(data), data[:9].decode("latin1")))
PYEOF
)
if [[ "$banner" == "4106:BANNER-OK" ]]; then
  ok "banner received intact and in order ($banner)"
else
  bad "ordering/integrity wrong (got '$banner', want '4106:BANNER-OK')"
fi

# ---- test 5: admin -------------------------------------------------------
note "test 5: admin status + rotate"
st=$(curl -s -H "X-Auth-Token: local-admin" "http://127.0.0.1:${ADMIN_PORT}/status")
[[ "$st" == *'"agent_connected":true'* ]] && ok "status reports agent connected" \
                                          || bad "status: $st"
rot=$(curl -s -X POST -H "X-Auth-Token: local-admin" "http://127.0.0.1:${ADMIN_PORT}/rotate")
[[ "$rot" == *'"success":true'* ]] && ok "rotate accepted" || bad "rotate: $rot"

# ---- test 6: rotation under load -----------------------------------------
# A rotation tears the session down while connections are in flight; the proxy
# must recover cleanly and keep serving.
note "test 6: rotation under load + recovery"
sleep 2  # let the previous rotate's reconnect settle
RPIDS=()
for i in 1 2 3 4 5 6; do
  curl -s --max-time 20 --socks5-hostname "$SOCKS" "http://127.0.0.1:${ORIGIN_PORT}/big.bin" -o /dev/null &
  RPIDS+=($!)
done
sleep 0.2  # connections now in flight
curl -s -X POST -H "X-Auth-Token: local-admin" "http://127.0.0.1:${ADMIN_PORT}/rotate" >/dev/null
# in-flight downloads are expected to drop; just reap them
wait "${RPIDS[@]}" 2>/dev/null
# wait for the agent to reconnect after rotation
reconn=0
for _ in $(seq 1 40); do
  st=$(curl -s -H "X-Auth-Token: local-admin" "http://127.0.0.1:${ADMIN_PORT}/status")
  [[ "$st" == *'"agent_connected":true'* ]] && { reconn=1; break; }
  sleep 0.25
done
alive=1
kill -0 "$TUNNELD_PID" 2>/dev/null || alive=0
kill -0 "$AGENTD_PID"  2>/dev/null || alive=0
got=$(dl "http://127.0.0.1:${ORIGIN_PORT}/big.bin" "$WORK/postrot.bin")
if [[ $alive == 1 && $reconn == 1 && "$got" == "$BIG_SHA" ]]; then
  ok "survived rotation under load; post-rotation download byte-exact"
else
  bad "rotation recovery failed (alive=$alive reconn=$reconn sha_ok=$([[ "$got" == "$BIG_SHA" ]] && echo y || echo n))"
fi

# ---- summary -------------------------------------------------------------
echo
echo "==== RESULT: $PASS passed, $FAIL failed ===="
if [[ $FAIL -ne 0 ]]; then
  echo "--- tunneld.log (tail) ---"; tail -n 25 "$WORK/tunneld.log"
  echo "--- agentd.log (tail) ---";  tail -n 25 "$WORK/agentd.log"
  exit 1
fi
