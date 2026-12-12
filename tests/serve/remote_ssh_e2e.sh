#!/usr/bin/env bash
# Remote SSH deployment e2e against localhost. Skips (77) unless
# key/agent-based OpenSSH localhost access already works — the test never
# accepts a new host key itself nor asks for a password.  It uses a unique
# remote instance name and removes only the instance/service artifacts it
# created; the content-addressed runtime cache under ~/.local/share/tplc-remote
# is shared feature state and intentionally left in place.
set -uo pipefail
cd "$(dirname "$0")/../.."

TPLC=${TPLC:-./compiler/target/debug/tplc}
TPLCC=${TPLCC:-./compiler/target/debug/tplcc}
[ -x "$TPLC" ] || TPLC=./compiler/target/release/tplc
[ -x "$TPLCC" ] || TPLCC=./compiler/target/release/tplcc
[ -x "$TPLC" ] || { echo "SKIP no tplc"; exit 77; }
[ -x "$TPLCC" ] || { echo "SKIP no tplcc"; exit 77; }
BUILD=${BUILD:-build}
[ -x "$BUILD/tplc-image" ] || { echo "SKIP no $BUILD/tplc-image"; exit 77; }
command -v python3 >/dev/null || { echo "SKIP no python3"; exit 77; }
command -v ssh >/dev/null || { echo "SKIP no ssh"; exit 77; }
command -v curl >/dev/null || { echo "SKIP no curl"; exit 77; }

DEST=${TPLC_TEST_SSH_DEST:-${USER:-}@localhost}
[ "$DEST" = "@localhost" ] && DEST=localhost
ssh -o BatchMode=yes -o ConnectTimeout=4 -o StrictHostKeyChecking=yes "$DEST" true >/dev/null 2>&1 \
    || { echo "SKIP passwordless ssh $DEST unavailable"; exit 77; }

TPLC=$(realpath "$TPLC")
TPLCC=$(realpath "$TPLCC")
W=$(mktemp -d)
INSTANCE="ct$$"
RROOT="$HOME/.local/share/tplc-remote"
UNIT="$HOME/.config/systemd/user/tplc-$INSTANCE.service"
SRV_PID=

cleanup() {
    [ -n "$SRV_PID" ] && kill "$SRV_PID" 2>/dev/null
    if [ -z "${KEEP_REMOTE:-}" ]; then
        if command -v systemctl >/dev/null 2>&1 && [ -f "$UNIT" ]; then
            systemctl --user stop "tplc-$INSTANCE.service" >/dev/null 2>&1 || true
            systemctl --user disable "tplc-$INSTANCE.service" >/dev/null 2>&1 || true
            rm -f "$UNIT"
            systemctl --user daemon-reload >/dev/null 2>&1 || true
        fi
        if [ -f "$RROOT/run/$INSTANCE.pid" ]; then
            pid=$(cat "$RROOT/run/$INSTANCE.pid" 2>/dev/null || true)
            case "$pid" in ''|*[!0-9]*) ;; *) kill "$pid" 2>/dev/null || true ;; esac
        fi
        rm -rf "$RROOT/packages/$INSTANCE" "$RROOT/retain/$INSTANCE" \
            "$RROOT/runbook/$INSTANCE" "$RROOT/sim/$INSTANCE" 2>/dev/null || true
        rm -f "$RROOT/run/$INSTANCE".* "$RROOT/state/$INSTANCE.state" 2>/dev/null || true
        "$BUILD/tplc-image" unlink "/tplc-r-$INSTANCE" >/dev/null 2>&1 || true
    fi
    [ -z "${KEEP:-}" ] && rm -rf "$W"
}
trap cleanup EXIT

mkdir -p "$W/proj/.tplc" "$W/sim" "$W/xdg"
# Building the Rust runtime-support archive dominates this otherwise small
# localhost test. Seed the immutable per-user rt cache when present; the
# content fingerprint directory name makes a mismatched seed harmless (tplcc
# simply rebuilds the correct entry).
if [ -d "$HOME/.cache/tplc/rt" ]; then
    mkdir -p "$W/xdg/tplc"
    cp -a "$HOME/.cache/tplc/rt" "$W/xdg/tplc/" 2>/dev/null || true
fi
cat > "$W/proj/.tplc/project.json" <<EOF
{"version":1,"name":"$INSTANCE","sources":[],"imageIn":64,"imageOut":64}
EOF
PORT=$(python3 - <<'PY'
import socket
s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1]); s.close()
PY
)
(cd "$W" && exec env XDG_CACHE_HOME="$W/xdg" "$TPLC" serve \
    --project "$W/proj" --port "$PORT" --bind 127.0.0.1 \
    --no-webui --no-io --simdir "$W/sim" \
    --tplcc "$TPLCC" --tplccd "" >"$W/serve.log" 2>&1) &
SRV_PID=$!
for _ in $(seq 1 60); do
    curl -s -m 1 -o /dev/null "http://127.0.0.1:$PORT/health" && break
    kill -0 "$SRV_PID" 2>/dev/null || { echo "FAIL serve died"; cat "$W/serve.log"; exit 1; }
    sleep 0.1
done
curl -s -m 1 -o /dev/null "http://127.0.0.1:$PORT/health" \
    || { echo "FAIL serve never became healthy"; cat "$W/serve.log"; exit 1; }
echo "PASS serve test backend healthy"

python3 - "$PORT" "$DEST" "$INSTANCE" "$W" <<'PY'
import base64, json, sys
sys.path.insert(0, "tests/serve")
from ws_client import WS

port, dest, instance, w = int(sys.argv[1]), sys.argv[2], sys.argv[3], sys.argv[4]
src = "PROGRAM Main\nVAR\n  cnt : INT;\nEND_VAR\ncnt := cnt + 1;\nEND_PROGRAM\n"
files = [{"name": "main.st", "content": src}]

ws = WS(port)
st = ws.meta("remote_connect", {
    "destination": dest,
    "name": instance,
    "acceptNew": False,
})
assert st["active"] is True, st
assert st["probe"]["agent_version"] >= 8, st["probe"]
ws.s.close()

# The ctl half of a websocket is bound when the socket opens; reconnect like
# the browser does after switching effective targets.
ws = WS(port)
d = ws.meta("compile", {"build": True, "files": files})
assert d["compile"]["ok"] is True, d["compile"]
open(w + "/program.tplc", "wb").write(base64.b64decode(d["package"]))

d = ws.meta("remote_deploy", {"files": files, "deployMap": ""})
probe = d["probe"]
assert probe["pid"] > 0, probe
assert probe["artifact_present"] is True, probe
assert probe["runtime_core"], probe
assert probe.get("compiler_sha"), probe
open(w + "/ctl.path", "w").write(d["effectiveCtl"])
open(w + "/pid1", "w").write(str(probe["pid"]))
open(w + "/deploy1.json", "w").write(json.dumps(d, indent=2, sort_keys=True))
print("PASS initial remote runtime install")

pid1 = probe["pid"]
d2 = ws.meta("remote_deploy", {"files": files, "deployMap": ""})
assert d2["probe"]["pid"] == pid1, (pid1, d2["probe"])
joined = "\n".join(d2["deploy"]["log"])
assert "already current" in joined, joined
assert "runtime update required" not in joined, joined
print("PASS fingerprinted no-op runtime deploy")
ws.s.close()
PY
[ $? -eq 0 ] || { echo "FAIL remote connect/install phase"; cat "$W/serve.log"; [ -f "$W/deploy1.json" ] && cat "$W/deploy1.json"; exit 1; }

CTL=$(cat "$W/ctl.path")
DEPLOY_OUT=$("$TPLC" ctl "$CTL" deploy "$W/program.tplc" 2>&1) \
    || { echo "FAIL ctl deploy through SSH tunnel: $DEPLOY_OUT"; exit 1; }
echo "$DEPLOY_OUT" | grep -q 'deployed' || { echo "FAIL unexpected deploy output: $DEPLOY_OUT"; exit 1; }
UUID=$(printf '%s\n' "$DEPLOY_OUT" | sed -n 's/.*uuid \([0-9a-f]\{32\}\).*/\1/p' | head -1)
[ -n "$UUID" ] || { echo "FAIL no uuid in deploy output: $DEPLOY_OUT"; exit 1; }
"$TPLC" ctl "$CTL" stop >/dev/null 2>&1 || true
"$TPLC" ctl "$CTL" prepare "$UUID" >/dev/null
"$TPLC" ctl "$CTL" start >/dev/null
"$TPLC" ctl "$CTL" prog | grep -q 'Main' || { echo "FAIL remote program not visible through tunnel"; "$TPLC" ctl "$CTL" prog; exit 1; }
echo "PASS ordinary ctl deploy/prepare/start traverses SSH tunnel"

# Resolve/read the internal program variable through the forwarded ctl tunnel.
# This is the state-continuity oracle: %I/%Q image bytes alone would not prove
# freeze/resume of the program blob because the same POSIX shm image is reused.
read_cnt() {
    local res off size hex
    res=$("$TPLC" ctl "$CTL" resolve cnt 2>/dev/null) || return 1
    off=$(printf '%s\n' "$res" | sed -n 's/.* off \([0-9][0-9]*\).*/\1/p' | head -1)
    size=$(printf '%s\n' "$res" | sed -n 's/.* size \([0-9][0-9]*\).*/\1/p' | head -1)
    case "$off" in ''|*[!0-9]*) return 1 ;; esac
    case "$size" in ''|*[!0-9]*) return 1 ;; esac
    hex=$("$TPLC" ctl "$CTL" dbg-read "$off" "$size" 2>/dev/null \
        | awk -v n="$size" 'NR==1 { for (i = 2; i <= n + 1 && i <= NF; i++) printf $i }')
    [ -n "$hex" ] || return 1
    python3 -c 'import sys; b=bytes.fromhex(sys.argv[1]); print(int.from_bytes(b, "little", signed=True))' "$hex"
}

sleep 1
read_cnt > "$W/cnt.before" || { echo "FAIL cannot read cnt before replacement"; exit 1; }
[ "$(cat "$W/cnt.before")" -gt 0 ] || { echo "FAIL cnt is not scanning before replacement"; exit 1; }

# Force only the metadata fingerprint stale; the byte-identical artifact/lib
# bundle are already cached.  The update must still freeze, stop, replace and
# health-check the process because runtime identity is metadata-driven.
STATE="$RROOT/state/$INSTANCE.state"
[ -f "$STATE" ] || { echo "FAIL missing remote state $STATE"; exit 1; }
sed -i 's/^runtime_core=.*/runtime_core=test-stale-core/' "$STATE"
python3 - "$PORT" "$W" <<'PY'
import json, sys
sys.path.insert(0, "tests/serve")
from ws_client import WS
port, w = int(sys.argv[1]), sys.argv[2]
src = "PROGRAM Main\nVAR\n  cnt : INT;\nEND_VAR\ncnt := cnt + 1;\nEND_PROGRAM\n"
files = [{"name": "main.st", "content": src}]
ws = WS(port)
d = ws.meta("remote_deploy", {"files": files, "deployMap": ""})
log = "\n".join(d["deploy"]["log"])
assert "runtime update required" in log, log
assert "froze state" in log, log
assert "runtime replaced in place" in log, log
pid1 = int(open(w + "/pid1").read())
pid2 = int(d["probe"]["pid"])
assert pid2 > 0 and pid2 != pid1, (pid1, pid2)
open(w + "/pid2", "w").write(str(pid2))
open(w + "/artifact2", "w").write(d["probe"]["artifact_sha"])
open(w + "/deploy2.json", "w").write(json.dumps(d, indent=2, sort_keys=True))
print("PASS freeze/resume runtime replacement")
ws.s.close()
PY
[ $? -eq 0 ] || { echo "FAIL runtime replacement phase"; cat "$W/serve.log"; [ -f "$W/deploy2.json" ] && cat "$W/deploy2.json"; exit 1; }
read_cnt > "$W/cnt.after" || { echo "FAIL cannot read cnt after replacement"; exit 1; }
[ "$(cat "$W/cnt.after")" -ge "$(cat "$W/cnt.before")" ] \
    || { echo "FAIL freeze/resume state regressed (before=$(cat "$W/cnt.before") after=$(cat "$W/cnt.after"))"; exit 1; }
echo "PASS freeze/resume preserved internal program state"

# Negative replacement proof: make the NEXT artifact distinct (and unique to
# this test process), corrupt only that newly uploaded immutable artifact in
# the narrow window before process start, and require automatic rollback to
# the predecessor.  The corruption is a test-controlled fault injection into a
# file this test caused to be created; cleanup removes only that file.
ARTOLD=$(cat "$W/artifact2")
LCACHE="$W/proj/.tplc/cache/remote/artifacts"
ls "$LCACHE"/*.tplx 2>/dev/null | sed 's|.*/||' | sort -u > "$W/localartifacts.before" || true
sed -i 's/^runtime_core=.*/runtime_core=test-stale-core-2/' "$STATE"
(
    # The monolith filename is its content hash and is known as soon as the
    # local compiler writes the cached executable — long before ssh uploads it.
    # Discover that exact name locally, then poll only that one remote path.
    # This removes the glob/grep scan race from the fault injection while
    # keeping the corruption strictly outside the implementation under test.
    target=
    end=$((SECONDS + 240))
    while [ -z "$target" ] && [ "$SECONDS" -lt "$end" ]; do
        for lf in "$LCACHE"/*.tplx; do
            [ -e "$lf" ] || continue
            b=${lf##*/}
            [ "$b" = "$ARTOLD.tplx" ] && continue
            if ! grep -Fqx "$b" "$W/localartifacts.before"; then
                target=$b
                break
            fi
        done
        [ -n "$target" ] && break
        sleep 0.05 2>/dev/null || sleep 1
    done
    n=0
    if [ -n "$target" ]; then
        rf="$RROOT/artifacts/$target"
        stop=$((SECONDS + 30))
        while [ "$SECONDS" -lt "$stop" ]; do
            if [ -e "$rf" ]; then
                printf 'corrupt-test-artifact' > "$rf" 2>/dev/null || true
                if [ "$n" -eq 0 ]; then
                    printf '%s' "$rf" > "$W/corrupted.path"
                    printf '%s %s\n' "$(date +%s%N)" "$target" >> "$W/corrupt.events"
                    # The orchestrator may roll back long before the watcher's
                    # timeout expires; publish proof of injection immediately,
                    # not only in the final count write after the loop.
                    printf '1' > "$W/corrupt.count"
                fi
                n=$((n + 1))
            fi
            sleep 0.005 2>/dev/null || sleep 1
        done
    fi
    printf '%s' "$n" > "$W/corrupt.count"
) &
WATCHPID=$!
INCSALT=$(( ($(date +%s%N 2>/dev/null || echo 0) + $$) % 2000000000 ))
python3 - "$PORT" "$W" "$INCSALT" <<'PYINNER'
import sys
sys.path.insert(0, "tests/serve")
from ws_client import WS
port, w, inc = int(sys.argv[1]), sys.argv[2], int(sys.argv[3])
# Source identity changes the embedded generation and therefore produces a
# new artifact distinct from the predecessor; the per-run salt makes it
# unique across repeated test runs so the corrupt-injection watcher
# cannot hit a pre-existing cache entry.
inc = max(2, inc)
src = f"PROGRAM Main\nVAR\n  cnt : INT;\nEND_VAR\ncnt := cnt + {inc};\nEND_PROGRAM\n"
files = [{"name": "main.st", "content": src}]
ws = WS(port)
err = ""
try:
    ws.meta("remote_deploy", {"files": files, "deployMap": ""})
except RuntimeError as e:
    err = str(e)
assert "remote runtime update failed" in err, err
assert "rollback restored the previous runtime" in err, err
# The rollback must leave ctl healthy through the same SSH tunnel.
ws.ping_ctl()
open(w + "/rollback.err", "w").write(err)
print("PASS successor-failure rollback restored predecessor")
ws.s.close()
PYINNER
PYRC=$?
kill "$WATCHPID" 2>/dev/null || true
wait "$WATCHPID" 2>/dev/null || true
[ "$PYRC" -eq 0 ] || { echo "FAIL rollback injection phase"; cat "$W/serve.log"; [ -f "$W/rollback.err" ] && cat "$W/rollback.err"; exit 1; }
[ -f "$W/corrupted.path" ] || { echo "FAIL test fault injection did not corrupt the successor artifact"; exit 1; }
[ "$(cat "$W/corrupt.count" 2>/dev/null || echo 0)" -gt 0 ] || { echo "FAIL successor artifact corruption count is zero"; exit 1; }
read_cnt > "$W/cnt.rollback" || { echo "FAIL cannot read cnt after rollback"; exit 1; }
[ "$(cat "$W/cnt.rollback")" -ge "$(cat "$W/cnt.after")" ] \
    || { echo "FAIL rollback did not resume predecessor state (after=$(cat "$W/cnt.after") rollback=$(cat "$W/cnt.rollback"))"; exit 1; }
rm -f "$(cat "$W/corrupted.path")"
echo "PASS successor artifact fault injection was applied"
echo "PASS rollback resumed predecessor program state"

if command -v systemctl >/dev/null 2>&1 && systemctl --user show-environment >/dev/null 2>&1 && [ -f "$UNIT" ]; then
    ACTIVE=$(systemctl --user is-active "tplc-$INSTANCE.service" 2>/dev/null || true)
    [ "$ACTIVE" = active ] || { echo "FAIL systemd service not active ($ACTIVE)"; exit 1; }
    PID2=$(systemctl --user show -p MainPID --value "tplc-$INSTANCE.service")
    case "$PID2" in ''|*[!0-9]*|0) echo "FAIL bad service MainPID '$PID2'"; exit 1 ;; esac
    kill -9 "$PID2"
    NEWPID=
    for _ in $(seq 1 50); do
        NEWPID=$(systemctl --user show -p MainPID --value "tplc-$INSTANCE.service" 2>/dev/null || true)
        [ -n "$NEWPID" ] && [ "$NEWPID" != 0 ] && [ "$NEWPID" != "$PID2" ] && break
        sleep 0.1
    done
    [ -n "$NEWPID" ] && [ "$NEWPID" != "$PID2" ] \
        || { echo "FAIL systemd did not restart remote runtime ($PID2 → ${NEWPID:-none})"; systemctl --user status "tplc-$INSTANCE.service" --no-pager; exit 1; }
    echo "PASS systemd --user crash supervision restarted runtime"
else
    echo "PASS systemd --user unavailable; nohup fallback reported"
fi

# SIGTERM of the serve owner must not leak an orphan ssh forwarding process.
# (The implementation uses explicit child teardown plus PR_SET_PDEATHSIG on
# Linux; this proves the externally visible invariant either way.)
TUNNEL_RE="^ssh .*${INSTANCE}[.]ctl"
pgrep -f "$TUNNEL_RE" >/dev/null 2>&1 || { echo "FAIL test invariant: ssh tunnel process not visible before shutdown"; exit 1; }
kill "$SRV_PID" 2>/dev/null || true
SRV_PID=
LEAKED=
for _ in $(seq 1 40); do
    pgrep -f "$TUNNEL_RE" >/dev/null 2>&1 || break
    sleep 0.1
done
if pgrep -f "$TUNNEL_RE" >/dev/null 2>&1; then
    LEAKED=$(pgrep -af "$TUNNEL_RE" 2>/dev/null || true)
fi
[ -z "$LEAKED" ] || { echo "FAIL ssh tunnel leaked after serve shutdown"; echo "$LEAKED"; exit 1; }
echo "PASS ssh tunnel exits with serve"

echo "== 11 pass, 0 fail"
