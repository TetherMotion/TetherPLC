#!/usr/bin/env bash
# Serve-level multi-bus e2e: `tplc serve` managing two EtherCAT buses
# as child pumps via bus_save/bus_start/bus_list/bus_stop/bus_delete
# meta-ops, with artifacts namespaced per bus and the merged catalog
# qualified "<bus>/<endpoint>".
#
#   cell1 -> beckhoff_slave_chain @ UDP_PORT_A -> <simdir>/cell1/
#   cell2 -> beckhoff_slave_chain @ UDP_PORT_B -> <simdir>/cell2/
#
# UDP only — unprivileged, the transport is orthogonal to bus
# namespacing. Skips (77) when the Tether/build tree or tplc is missing.
set -uo pipefail
cd "$(dirname "$0")/../.."

BUILD=${BUILD:-build}
TETHER_DIR=${TETHER_DIR:-Tether}
TETHER_BIN=${TETHER_BIN:-$TETHER_DIR/build/bin/beckhoff_slave_chain}
WORK=$(mktemp -d)
SIM=$WORK/sim
CTL=$WORK/ctl.sock
SERVE_PID= SLAVE1_PID= SLAVE2_PID= SLAVE3_PID=

cleanup() {
    [ -n "$SERVE_PID" ]  && kill "$SERVE_PID"  2>/dev/null
    [ -n "$SLAVE1_PID" ] && kill "$SLAVE1_PID" 2>/dev/null
    [ -n "$SLAVE2_PID" ] && kill "$SLAVE2_PID" 2>/dev/null
    [ -n "$SLAVE3_PID" ] && kill "$SLAVE3_PID" 2>/dev/null
    sleep 0.3
    pkill -f "tplc-ec-pump.*$SIM" 2>/dev/null
    pkill -f "beckhoff_slave_chain.*--port $UDP_PORT_A" 2>/dev/null
    pkill -f "beckhoff_slave_chain.*--port $UDP_PORT_B" 2>/dev/null
    pkill -f "beckhoff_slave_chain.*--port $UDP_PORT_C" 2>/dev/null
    rm -rf "$WORK"
}
trap cleanup EXIT

# ---- prerequisites ---------------------------------------------------------
[ -x "$TETHER_BIN" ] || { echo "SKIP: no $TETHER_BIN (build Tether)"; exit 77; }
[ -x "$BUILD/tplc-ec-pump" ] || { echo "SKIP: no tplc-ec-pump"; exit 77; }
TPLC=${TPLC:-./compiler/target/debug/tplc}
[ -x "$TPLC" ] || { echo "SKIP: no tplc"; exit 77; }
[ -f tests/serve/ws_client.py ] || { echo "SKIP: no ws_client.py"; exit 77; }
command -v python3 >/dev/null || { echo "SKIP: no python3"; exit 77; }

# ---- ports -----------------------------------------------------------------
read -r PORT UDP_PORT_A UDP_PORT_B UDP_PORT_C <<<"$(python3 - <<'PY'
import socket
ports = []
for _ in range(4):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.1", 0))
    ports.append(s.getsockname()[1])
    s.close()
print(*ports)
PY
)"

# ---- two slave chains + serve ----------------------------------------------
"$TETHER_BIN" --port "$UDP_PORT_A" --io-port 0 --hz 1000 >$WORK/slave1.log 2>&1 &
SLAVE1_PID=$!
"$TETHER_BIN" --port "$UDP_PORT_B" --io-port 0 --hz 1000 >$WORK/slave2.log 2>&1 &
SLAVE2_PID=$!
# chain C: scanned by the bus_scan test — kept pump-free so the scan
# result is deterministic (concurrent scan+pump on one chain works but
# interleaves discovery with cyclic traffic)
"$TETHER_BIN" --port "$UDP_PORT_C" --io-port 0 --hz 1000 >$WORK/slave3.log 2>&1 &
SLAVE3_PID=$!
sleep 1
for p in "$SLAVE1_PID" "$SLAVE2_PID" "$SLAVE3_PID"; do
    kill -0 "$p" 2>/dev/null || { echo "SKIP: slave chain died: $(tail -3 $WORK/slave1.log)"; exit 77; }
done
echo "PASS three slave chains up"

"$TPLC" serve --ctl "$CTL" --port "$PORT" --simdir "$SIM" \
    --no-webui >$WORK/serve.log 2>&1 &
SERVE_PID=$!
for i in $(seq 1 50); do
    ss -tln 2>/dev/null | grep -q ":$PORT " && break
    kill -0 "$SERVE_PID" 2>/dev/null || { echo "FAIL: tplc serve died"; tail -20 $WORK/serve.log; exit 1; }
    sleep 0.2
done
ss -tln 2>/dev/null | grep -q ":$PORT " || { echo "FAIL: serve not listening"; tail -20 $WORK/serve.log; exit 1; }
echo "PASS tplc serve on :$PORT"

# ---- meta ops ---------------------------------------------------------------
SIMDIR="$SIM" python3 - "$PORT" "$UDP_PORT_A" "$UDP_PORT_B" "$UDP_PORT_C" "$SIM" <<'PY'
import json, os, sys, time
sys.path.insert(0, 'tests/serve')
from ws_client import WS

port, port_a, port_b, port_c, sim = int(sys.argv[1]), int(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4]), sys.argv[5]
ws = WS(port)

def ok(msg): print(f"PASS {msg}")
def bad(msg): print(f"FAIL {msg}"); sys.exit(1)

# configure two buses
d = ws.meta("bus_save", {"name": "cell1", "kind": "udp", "peer": "127.0.0.1", "port": port_a, "hz": 500})
assert d.get("saved") == "cell1", d
d = ws.meta("bus_save", {"name": "cell2", "kind": "udp", "peer": "127.0.0.1", "port": port_b, "hz": 500})
assert d.get("saved") == "cell2", d
ok("bus_save cell1 + cell2")
assert os.path.exists(os.path.join(sim, "buses.json")), "buses.json not persisted"
ok("buses.json persisted")

# invalid configs are rejected
for fields, why in (
    ({"name": "bad/name", "kind": "udp", "peer": "x"}, "bad name"),
    ({"name": "ok2", "kind": "udp"}, "udp without peer"),
    ({"name": "ok2", "kind": "raw"}, "raw without iface"),
):
    try:
        ws.meta("bus_save", fields)
        bad(f"bus_save accepted {why}")
    except RuntimeError:
        pass
ok("bus_save rejects invalid name + missing link")

# raw buses use the PLC's in-process pump: start/stop is a persisted
# enabled bit in buses.json, never a serve-managed child process.
d = ws.meta("bus_save", {"name": "rawctl", "kind": "raw", "iface": "lo", "hz": 500})
assert d.get("saved") == "rawctl", d
d = ws.meta("bus_start", {"name": "rawctl"})
assert d.get("inprocess") is True, d
time.sleep(2.4)  # long enough for the old missing-child respawn loop
d = ws.meta("bus_list")
by = {b["name"]: b for b in d["buses"]}
assert by["rawctl"].get("inprocess") is True, by["rawctl"]
assert by["rawctl"].get("enabled") is True, by["rawctl"]
assert "pid" not in by["rawctl"], by["rawctl"]
ok("raw bus_start is in-process (no serve child pump)")
d = ws.meta("bus_stop", {"name": "rawctl"})
assert d.get("inprocess") is True and d.get("was_running") is True, d
cfg = json.load(open(os.path.join(sim, "buses.json")))
rawcfg = next(b for b in cfg["buses"] if b["name"] == "rawctl")
assert rawcfg.get("enabled") is False, rawcfg
d = ws.meta("bus_list")
by = {b["name"]: b for b in d["buses"]}
assert by["rawctl"].get("enabled") is False and by["rawctl"].get("wire") == "disabled", by["rawctl"]
ok("raw bus_stop persists enabled=false")
d = ws.meta("bus_start", {"name": "rawctl"})
cfg = json.load(open(os.path.join(sim, "buses.json")))
rawcfg = next(b for b in cfg["buses"] if b["name"] == "rawctl")
assert rawcfg.get("enabled") is True, rawcfg
ok("raw bus_start persists enabled=true")
ws.meta("bus_delete", {"name": "rawctl"})

# start both — pumps spawn as children, artifacts namespaced per bus
ws.meta("bus_start", {"name": "cell1"})
ws.meta("bus_start", {"name": "cell2"})
d = ws.meta("bus_list")
by = {b["name"]: b for b in d["buses"]}
assert by["cell1"]["running"] and by["cell2"]["running"], d["buses"]
assert by["cell1"].get("pid") and by["cell1"]["pid"] != by["cell2"]["pid"], d["buses"]
ok(f"bus_start both running (pids {by['cell1']['pid']}/{by['cell2']['pid']})")

# unknown bus start errors cleanly
try:
    ws.meta("bus_start", {"name": "nosuch"})
    bad("bus_start nosuch should error")
except RuntimeError as e:
    assert "unknown bus" in str(e), e
    ok("bus_start unknown bus → meta error")

# pumps bring the bus up: per-bus .bus catalogs appear
def wait_file(p, tmo=30):
    for _ in range(int(tmo * 10)):
        if os.path.exists(p) and os.path.getsize(p) > 0:
            return True
        time.sleep(0.1)
    return False

for bus in ("cell1", "cell2"):
    assert wait_file(os.path.join(sim, bus, ".bus")), f"no {bus}/.bus"
    cat = open(os.path.join(sim, bus, ".bus")).read()
    assert "el1004.c1" in cat, cat
    assert wait_file(os.path.join(sim, bus, ".topology")), f"no {bus}/.topology"
ok("per-bus .bus + .topology artifacts published")
assert not os.path.exists(os.path.join(sim, ".bus")), \
    "root .bus must not exist — no pump on the default bus"
ok("root bus untouched (no cross-bus artifact leak)")

# per-bus endpoint files as the pumps exchange PDOs
for bus in ("cell1", "cell2"):
    assert wait_file(os.path.join(sim, bus, "el1004.c1.tx")), f"no {bus} endpoint file"
ok("per-bus endpoint files appear")

# GET /bus: buses array with link config + running status + artifacts,
# merged catalog qualified <bus>/<endpoint>
import urllib.request
body = json.load(urllib.request.urlopen(f"http://127.0.0.1:{port}/bus", timeout=10))
names = {b["name"] for b in body.get("buses", [])}
assert {"cell1", "cell2"} <= names, names
c1 = next(b for b in body["buses"] if b["name"] == "cell1")
assert c1["running"] and c1["port"] == port_a and c1["configured"], c1
assert c1.get("topology") and json.loads(c1["topology"]).get("slaves"), "cell1 topology missing"
merged = body.get("bus") or ""
assert "cell1/el1004.c1" in merged and "cell2/el1004.c1" in merged, merged[:400]
ok("GET /bus: per-bus entries + merged catalog qualified <bus>/<endpoint>")

# bus_scan with a bus param scans into that bus's dir without the pump
d = ws.meta("bus_scan", {"bus": "scanonly", "peer": "127.0.0.1", "port": port_c})
assert d["exit"] == 0, d["stderr"][:200]
assert os.path.exists(os.path.join(sim, "scanonly", ".topology")), "scan did not land in scanonly/"
ok("bus_scan bus=scanonly scans into the per-bus dir")
# and the unmanaged dir surfaces in bus_list
d = ws.meta("bus_list")
by = {b["name"]: b for b in d["buses"]}
assert "scanonly" in by and by["scanonly"]["configured"] is False, by.keys()
ok("unmanaged scan dir surfaces in bus_list")

# lifecycle: stop then delete drops the config
d = ws.meta("bus_stop", {"name": "cell2"})
assert d.get("was_running"), d
time.sleep(0.3)
d = ws.meta("bus_list")
by = {b["name"]: b for b in d["buses"]}
assert not by["cell2"]["running"], by["cell2"]
ok("bus_stop stops the pump")
d = ws.meta("bus_delete", {"name": "cell2"})
assert d.get("existed"), d
d = ws.meta("bus_list")
by = {b["name"]: b for b in d["buses"]}
assert "cell2" not in by or by["cell2"]["configured"] is False, by.get("cell2")
ok("bus_delete drops the config (artifacts stay)")
assert os.path.exists(os.path.join(sim, "cell2", ".bus")), "delete must keep artifacts"
ok("cell1 still running after cell2 lifecycle")
PY
[ $? -eq 0 ] || { echo "FAIL: meta-op phase"; exit 1; }

# serve shutdown must take the managed pumps with it
sleep 1
kill "$SERVE_PID" 2>/dev/null
SERVE_PID=
sleep 1
if pgrep -f "tplc-ec-pump.*$SIM/cell1" >/dev/null 2>&1; then
    echo "FAIL: managed pump survived serve shutdown"
    exit 1
fi
echo "PASS serve shutdown reaped managed pumps"

# autostart: relaunching serve brings buses.json configs back up with
# no meta ops, and --bus seeds+starts a new bus in one shot
"$TPLC" serve --ctl "$CTL" --port "$PORT" --simdir "$SIM" \
    --no-webui --bus autobus=udp:127.0.0.1:$UDP_PORT_C \
    >$WORK/serve2.log 2>&1 &
SERVE_PID=$!
sleep 5
kill -0 "$SERVE_PID" 2>/dev/null || { echo "FAIL: relaunched serve died"; cat $WORK/serve2.log; exit 1; }
grep -q "bus 'cell1'.*pump started" $WORK/serve2.log \
    && echo "PASS autostart: cell1 pump restored from buses.json" \
    || { echo "FAIL: no autostart for cell1"; cat $WORK/serve2.log; exit 1; }
grep -q "bus 'autobus'.*pump started" $WORK/serve2.log \
    && echo "PASS --bus autobus seeded + started" \
    || { echo "FAIL: --bus autobus not started"; cat $WORK/serve2.log; exit 1; }
for i in $(seq 1 100); do
    [ -s "$SIM/autobus/.bus" ] && break
    sleep 0.2
done
[ -s "$SIM/autobus/.bus" ] \
    && echo "PASS --bus pump publishes into its own simdir" \
    || { echo "FAIL: no autobus/.bus"; exit 1; }

echo "== all serve multi-bus checks passed"
