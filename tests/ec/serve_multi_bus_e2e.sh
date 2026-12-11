#!/usr/bin/env bash
# Serve-level multi-bus e2e: `tplc serve` managing EtherCAT bus
# configuration via bus_save/bus_start/bus_list/bus_stop/bus_delete
# meta-ops. Cyclic pumping is PLC-owned in-process for both raw and
# udp buses — serve's role is the lifecycle bit in buses.json, scan
# tooling, and artifact namespacing. Pumping proof with a live PLC
# lives in serve_inprocess_e2e.sh; this test covers the management
# plane without a PLC (no runtime is spawned, so no cyclic artifacts
# appear — that absence is itself part of the contract).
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
    for p in $(pgrep -x tplc-ec-pump 2>/dev/null); do kill "$p" 2>/dev/null; done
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

# start both — udp is in-process like raw: the meta-op persists the
# enabled bit and reports inprocess, never a serve child pid
d = ws.meta("bus_start", {"name": "cell1"})
assert d.get("inprocess") is True, d
ws.meta("bus_start", {"name": "cell2"})
d = ws.meta("bus_list")
by = {b["name"]: b for b in d["buses"]}
assert by["cell1"].get("inprocess") is True and by["cell2"].get("inprocess") is True, d["buses"]
assert "pid" not in by["cell1"] and "pid" not in by["cell2"], d["buses"]
assert by["cell1"]["enabled"] and by["cell2"]["enabled"], d["buses"]
ok("bus_start udp buses is in-process (no serve child pump)")

# unknown bus start errors cleanly
try:
    ws.meta("bus_start", {"name": "nosuch"})
    bad("bus_start nosuch should error")
except RuntimeError as e:
    assert "unknown bus" in str(e), e
    ok("bus_start unknown bus → meta error")

# without a running PLC nothing pumps: cyclic artifacts must NOT
# appear — serve no longer owns pump children for udp/raw. (positive
# artifact proof with a live PLC: serve_inprocess_e2e.sh)
time.sleep(1.5)
for bus in ("cell1", "cell2"):
    assert not os.path.exists(os.path.join(sim, bus, ".bus")), \
        f"{bus}/.bus appeared without a PLC — serve must not pump udp"
ok("no cyclic artifacts without a PLC (serve does not pump udp)")

# GET /bus: buses array with link config + running status + artifacts,
# merged catalog qualified <bus>/<endpoint>
import urllib.request
body = json.load(urllib.request.urlopen(f"http://127.0.0.1:{port}/bus", timeout=10))
names = {b["name"] for b in body.get("buses", [])}
assert {"cell1", "cell2"} <= names, names
c1 = next(b for b in body["buses"] if b["name"] == "cell1")
assert c1["port"] == port_a and c1["configured"], c1
assert c1.get("inprocess") is True, c1
ok("GET /bus: per-bus entries report in-process ownership")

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
assert d.get("inprocess") is True, d
time.sleep(0.3)
cfg = json.load(open(os.path.join(sim, "buses.json")))
c2cfg = next(b for b in cfg["buses"] if b["name"] == "cell2")
assert c2cfg.get("enabled") is False, c2cfg
d = ws.meta("bus_list")
by = {b["name"]: b for b in d["buses"]}
assert not by["cell2"]["running"] and not by["cell2"]["enabled"], by["cell2"]
ok("bus_stop persists enabled=false for udp")
d = ws.meta("bus_delete", {"name": "cell2"})
assert d.get("existed"), d
d = ws.meta("bus_list")
by = {b["name"]: b for b in d["buses"]}
assert "cell2" not in by or by["cell2"]["configured"] is False, by.get("cell2")
ok("bus_delete drops the config (artifacts stay)")
# cell2 never had cyclic artifacts (no PLC) — the keep-artifacts
# contract is proven on scanonly's scan output surviving cell2's delete
assert os.path.exists(os.path.join(sim, "scanonly", ".topology")), \
    "delete of another bus must not touch scan artifacts"
assert by["cell1"]["enabled"] is True, by["cell1"]
ok("cell1 still enabled after cell2 lifecycle")
PY
[ $? -eq 0 ] || { echo "FAIL: meta-op phase"; exit 1; }

# no serve-managed pumps exist at all: shutdown is trivially clean.
# (a stray tplc-ec-pump would mean the architecture regressed)
kill "$SERVE_PID" 2>/dev/null
SERVE_PID=
sleep 1
if pgrep -x tplc-ec-pump >/dev/null 2>&1; then
    echo "FAIL: tplc-ec-pump exists — serve must never spawn cyclic pumps"
    exit 1
fi
echo "PASS no cyclic pump processes exist (in-process architecture)"

# autostart: relaunching serve brings buses.json configs back up with
# no meta ops, and --bus seeds+starts a new bus in one shot
"$TPLC" serve --ctl "$CTL" --port "$PORT" --simdir "$SIM" \
    --no-webui --bus autobus=udp:127.0.0.1:$UDP_PORT_C \
    >$WORK/serve2.log 2>&1 &
SERVE_PID=$!
sleep 5
kill -0 "$SERVE_PID" 2>/dev/null || { echo "FAIL: relaunched serve died"; cat $WORK/serve2.log; exit 1; }
grep -q "bus 'cell1'.*in-process pumping" $WORK/serve2.log \
    && echo "PASS autostart: cell1 enabled state restored from buses.json" \
    || { echo "FAIL: no autostart for cell1"; cat $WORK/serve2.log; exit 1; }
grep -q "bus 'autobus'.*in-process pumping" $WORK/serve2.log \
    && echo "PASS --bus autobus seeded + enabled" \
    || { echo "FAIL: --bus autobus not enabled"; cat $WORK/serve2.log; exit 1; }

echo "== all serve multi-bus checks passed"
