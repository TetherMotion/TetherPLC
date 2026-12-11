#!/usr/bin/env bash
# `tplc serve --auto-rt` shutdown regression: stopping serve must reap
# the deploy-map runtime it owns — tether-plc-bridge, its tether-plc
# child, the helper processes, and the POSIX image shm.  Before this
# coverage, serve exited while the bridge kept pumping deploy.map.
# Exit 77 = missing toolchain.
set -uo pipefail
cd "$(dirname "$0")/../.."

TPLC=${TPLC:-./compiler/target/debug/tplc}
TPLCC=${TPLCC:-./compiler/target/debug/tplcc}
[ -x "$TPLC" ] || TPLC=./compiler/target/release/tplc
[ -x "$TPLCC" ] || TPLC=./compiler/target/release/tplcc
[ -x "$TPLC" ] || { echo "SKIP no tplc"; exit 77; }
[ -x "$TPLCC" ] || { echo "SKIP no tplcc"; exit 77; }
BUILD=${BUILD:-build}
for bin in tether-plc tether-plc-bridge tplc-image; do
    [ -x "$BUILD/$bin" ] || { echo "SKIP no $BUILD/$bin"; exit 77; }
done
command -v python3 >/dev/null || { echo "SKIP no python3"; exit 77; }
TPLC=$(realpath "$TPLC")
TPLCC=$(realpath "$TPLCC")

W=$(mktemp -d)
SRV_PID=
SRV_NUM=
IMG_NAME="svcsvc$$"
IMG="/tplc-$IMG_NAME"
PROJ=$W/proj
SIM=$W/sim
CTL=$W/ctl.sock

cleanup() {
    [ -n "$SRV_PID" ] && kill "$SRV_PID" 2>/dev/null
    # Give serve's own shutdown path a moment before the fallback sweep.
    sleep 0.5
    pkill -f "$W" 2>/dev/null || true
    rm -rf "$W"
}
trap cleanup EXIT

mkdir -p "$PROJ/.tplc" "$SIM" "$W/noproj" "$W/xdg"
cat > "$PROJ/.tplc/project.json" <<EOF
{"version":1,"name":"$IMG_NAME","sources":[],"imageIn":64,"imageOut":64}
EOF

PORT=$(python3 - <<'PY'
import socket
s = socket.socket()
s.bind(("127.0.0.1", 0))
print(s.getsockname()[1])
s.close()
PY
)

(cd "$W/noproj" && exec env XDG_CACHE_HOME="$W/xdg" "$TPLC" serve \
    --project "$PROJ" --port "$PORT" --ctl "$CTL" --auto-rt \
    --simdir "$SIM" --no-webui \
    --tplcc "$TPLCC" --tplccd "" \
    >"$W/serve.log" 2>&1) &
SRV_PID=$!
SRV_NUM=$SRV_PID

for _ in $(seq 1 50); do
    curl -s -m 1 -o /dev/null "http://127.0.0.1:$PORT/health" && break
    kill -0 "$SRV_PID" 2>/dev/null || { echo "FAIL: tplc serve died"; cat "$W/serve.log"; exit 1; }
    sleep 0.1
done
curl -s -m 1 -o /dev/null "http://127.0.0.1:$PORT/health" \
    || { echo "FAIL: tplc serve not healthy"; cat "$W/serve.log"; exit 1; }
echo "PASS tplc serve --auto-rt listening"

# Compile a package through the normal meta-op path, then inject a
# minimal DEPLOY_MAP.  pkgmap updates last_pkg, which is what makes the
# auto-rt supervisor choose tether-plc-bridge over plain tether-plc.
python3 - "$PORT" <<'PY'
import base64, sys
sys.path.insert(0, "tests/serve")
from ws_client import WS

ws = WS(int(sys.argv[1]))
src = "PROGRAM Main\nEND_PROGRAM\n"
d = ws.meta("compile", {"build": True, "files": [{"name": "main.st", "content": src}]})
assert d["compile"]["ok"] is True, d["compile"]
assert d.get("exit") == 0, d
pkg = base64.b64decode(d["package"])
map_text = (
    "image in 1 out 1\n"
    "in off=0 size=1 key=sim_in\n"
    "out off=0 size=1 key=sim_out safe=zero\n"
)
d = ws.meta("pkgmap", {"package": base64.b64encode(pkg).decode(), "map": map_text})
assert d.get("package"), d
print("PASS compile + DEPLOY_MAP package accepted")
PY
[ $? -eq 0 ] || { echo "FAIL: package/meta phase"; cat "$W/serve.log"; exit 1; }

BRIDGE_PID=
for _ in $(seq 1 100); do
    BRIDGE_PID=$(pgrep -f "tether-plc-bridge .*--map $SIM/deploy.map" | head -n1 || true)
    [ -n "$BRIDGE_PID" ] && break
    kill -0 "$SRV_PID" 2>/dev/null || { echo "FAIL: serve died before bridge spawn"; cat "$W/serve.log"; exit 1; }
    sleep 0.1
done
[ -n "$BRIDGE_PID" ] || { echo "FAIL: deploy-map bridge never spawned"; cat "$W/serve.log"; exit 1; }
echo "PASS deploy-map bridge spawned (pid $BRIDGE_PID)"

PLC_PID=$(pgrep -P "$BRIDGE_PID" -f "tether-plc --image" | head -n1 || true)
[ -n "$PLC_PID" ] || { echo "FAIL: bridge has no tether-plc child"; cat "$W/serve.log"; exit 1; }
echo "PASS bridge plc child running (pid $PLC_PID)"

for _ in $(seq 1 100); do
    [ -f "$SIM/sim_out" ] && break
    sleep 0.1
done
[ -f "$SIM/sim_out" ] || { echo "FAIL: deploy map did not pump sim_out"; cat "$W/serve.log"; exit 1; }
echo "PASS deploy.map file transport is live"

# tplc serve now spawns tplc-io by default: the WebUI's /tether-io
# bridge must upgrade instead of showing "IO bridge unavailable".
CODE=000
for _ in $(seq 1 100); do
    CODE=$(curl -s -o /dev/null -w '%{http_code}' -m 1 \
        -H 'Connection: Upgrade' -H 'Upgrade: websocket' \
        -H 'Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==' \
        -H 'Sec-WebSocket-Version: 13' \
        "http://127.0.0.1:$PORT/tether-io" || true)
    [ "$CODE" = 101 ] && break
    sleep 0.1
done
[ "$CODE" = 101 ] || { echo "FAIL: /tether-io did not upgrade (HTTP $CODE)"; cat "$W/serve.log"; exit 1; }
echo "PASS /tether-io bridge upgrades by default"

HELPER_PIDS=$(pgrep -P "$PLC_PID" | tr '\n' ' ' || true)
[ -n "$HELPER_PIDS" ] && echo "PASS runtime helpers present: $HELPER_PIDS"

# Start the program, then change the deploy map and start it again
# through /ws.  PROG_START sets map_dirty; the supervisor restarts the
# runtime to apply the new map and must come back RUNNING — a --stopped
# replacement leaves MAIN idle while the bus is still exchanging.
python3 - "$PORT" <<'PY'
import base64, struct, sys, time
sys.path.insert(0, "tests/serve")
from ws_client import WS

ws = WS(int(sys.argv[1]))

def ctl(op, payload=b""):
    req = int(time.time() * 1000) & 0xffffffff
    frame = struct.pack("<HHIQ", op, 0, len(payload), req) + payload
    ws.send(frame, op=0x2)
    while True:
        o, pl = ws.recv()
        if o != 0x2 or len(pl) < 16:
            continue
        t, fl, ln = struct.unpack("<HHI", pl[:8])
        rid = struct.unpack("<Q", pl[8:16])[0]
        if rid != req:
            continue
        body = pl[16:16 + ln]
        if fl & 0x8000:
            raise RuntimeError(body.decode(errors="replace"))
        return t, body

def prog_state():
    _, pl = ctl(0x0307)          # PROG_STATUS; state byte at offset 80
    return pl[80] if len(pl) > 80 else -1

ctl(0x0302)                      # PROG_START on the initial map
for _ in range(100):
    if prog_state() == 1:
        break
    time.sleep(0.1)
assert prog_state() == 1, f"program did not start: {prog_state()}"

src = "PROGRAM Main\nEND_PROGRAM\n"
d = ws.meta("compile", {"build": True, "files": [{"name": "main.st", "content": src}]})
assert d["compile"]["ok"] is True, d["compile"]
pkg = base64.b64decode(d["package"])
map_text = (
    "image in 1 out 1\n"
    "in off=0 size=1 key=sim_in2\n"
    "out off=0 size=1 key=sim_out safe=zero\n"
)
d = ws.meta("pkgmap", {"package": base64.b64encode(pkg).decode(), "map": map_text})
assert d.get("package"), d

ctl(0x0303)                      # PROG_STOP
for _ in range(100):
    if prog_state() == 0:
        break
    time.sleep(0.1)
ctl(0x0302)                      # PROG_START → map_dirty + drift restart
print("PASS map-change start accepted")
PY
[ $? -eq 0 ] || { echo "FAIL: map-change restart phase"; cat "$W/serve.log"; exit 1; }

OLD_BRIDGE=$BRIDGE_PID
for _ in $(seq 1 100); do
    NEW_BRIDGE=$(pgrep -f "tether-plc-bridge .*--map $SIM/deploy.map" | head -n1 || true)
    if [ -n "$NEW_BRIDGE" ] && [ "$NEW_BRIDGE" != "$OLD_BRIDGE" ]; then
        BRIDGE_PID=$NEW_BRIDGE
        break
    fi
    sleep 0.1
done
[ -n "$BRIDGE_PID" ] && [ "$BRIDGE_PID" != "$OLD_BRIDGE" ] \
    || { echo "FAIL: map-change did not restart the bridge"; cat "$W/serve.log"; exit 1; }
for _ in $(seq 1 100); do
    PLC_PID=$(pgrep -P "$BRIDGE_PID" -f "tether-plc --image" | head -n1 || true)
    [ -n "$PLC_PID" ] && break
    sleep 0.1
done
[ -n "$PLC_PID" ] || { echo "FAIL: restarted bridge has no plc child"; cat "$W/serve.log"; exit 1; }
HELPER_PIDS=$(pgrep -P "$PLC_PID" | tr '\n' ' ' || true)
for _ in $(seq 1 100); do
    "$TPLC" ctl "$CTL" prog 2>/dev/null | grep -q "state running" && break
    sleep 0.1
done
"$TPLC" ctl "$CTL" prog 2>/dev/null | grep -q "state running" \
    || { echo "FAIL: map-change restart left the program stopped"; "$TPLC" ctl "$CTL" prog || true; exit 1; }
echo "PASS map-change restart kept the program running (pid $PLC_PID)"

kill -TERM "$SRV_PID"
for _ in $(seq 1 100); do
    kill -0 "$SRV_PID" 2>/dev/null || break
    sleep 0.1
done
if kill -0 "$SRV_PID" 2>/dev/null; then
    echo "FAIL: tplc serve ignored SIGTERM"
    cat "$W/serve.log"
    exit 1
fi
SRV_PID=
echo "PASS tplc serve exited"
sleep 0.5

for pid in "$BRIDGE_PID" "$PLC_PID" $HELPER_PIDS; do
    if [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null; then
        echo "FAIL: runtime pid $pid survived serve shutdown"
        ps -fp "$pid" || true
        exit 1
    fi
done
echo "PASS bridge/plc/helper processes reaped"

if pgrep -f "tether-plc.*$CTL" >/dev/null 2>&1 \
   || pgrep -f "tether-plc-bridge.*$SIM/deploy.map" >/dev/null 2>&1; then
    echo "FAIL: runtime process survived serve shutdown"
    ps -eo pid,ppid,pgid,cmd | rg "tether-plc.*($CTL|$SIM/deploy.map)" | rg -v rg || true
    exit 1
fi
echo "PASS no ctl/deploy.map runtime processes remain"

if [ -e "/dev/shm/${IMG#/}" ]; then
    echo "FAIL: process image shm ${IMG} survived shutdown"
    ls -l "/dev/shm/${IMG#/}" || true
    exit 1
fi
echo "PASS process image shm released"

if [ -e "$CTL" ]; then
    echo "FAIL: ctl socket survived shutdown"
    ls -l "$CTL" || true
    exit 1
fi
TMP=${TMPDIR:-/tmp}
if [ -e "$TMP/tplc-serve-$SRV_NUM.tplc" ]; then
    echo "FAIL: staged boot package survived shutdown"
    ls -l "$TMP/tplc-serve-$SRV_NUM.tplc" || true
    exit 1
fi
echo "PASS ctl socket and staged package cleaned"

echo "== serve auto-rt shutdown cleanup passed"
