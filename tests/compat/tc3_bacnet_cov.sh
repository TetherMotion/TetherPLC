#!/usr/bin/env bash
# tc3_bacnet_cov.sh — Tc3_BACnet ABI v2 listener coverage: build
# compat/tc3/tc3_bacnet.st as a --library package, consume
# tests/compat/tc3_bacnet_cov_case.st via --lib, and replay an
# autonomous BACnet/IP exchange through tether-plc-sim against
# the real tplc-bacnet transport. tests/compat/
# bacnet_test_peer.py answers the SubscribeCOV with a Simple-ACK,
# emits one COV-Notification ~0.4 s later plus a
# ConfirmedCOV-Notification (issueConfirmedNotifications was set)
# and verifies the DUT's Simple-ACK, answers Who-Has with an
# I-Have, ACKs the lifetime-0 cancel, and answers a unicast
# ReadProperty with a 3-segment Complex-ACK (--seg) that the
# service must reassemble, answers a ReadPropertyMultiple
# (svc 14) with a 4-result Complex-ACK (two values + one
# propertyAccessError), answers the ABI v4 event/alarm
# queries: GetEventInformation (svc 29) with a one-summary
# Complex-ACK + moreEvents, GetAlarmSummary (svc 3) with a
# two-summary Complex-ACK, and AcknowledgeAlarm (svc 0) with a
# Simple-ACK, emits one Unconfirmed + one Confirmed
# EventNotification (ABI v5) that the listener queue must decode
# (the confirmed one is Simple-ACKed), acts as a mini-BBMD
# for the ABI v6 Foreign-Device path: answers Register-FD with a
# BVLL Result (0x0000), sees the TTL refreshes, and pushes one
# unconfirmed + one confirmed EventNotification as Forwarded-NPDU
# (the confirmed one's Simple-ACK goes to the embedded
# bvlciAddress), and plays the FD side of the ABI v7 BBMD role:
# registers with the DUT, reads back the FDT/BDT, writes a BDT
# entry pointing at itself, deletes + unregisters + re-registers,
# and its Distribute-Broadcast comes back as a Forwarded-NPDU.
# The program packs 17 checks into %QD0; the last
# step expects 0x1ffff. Unicast only
# (127.0.0.1) — no broadcast probe needed. Runs without --scan:
# the PLC free-runs at its task period and each step samples the
# next committed scan.
# Requires: tplcc, tether-plc, tether-plc-sim, tplc-image, python3
# (skip 77).
set -uo pipefail
cd "$(dirname "$0")/../.."

TPLCC=${TPLCC:-./compiler/target/debug/tplcc}
BUILD=${BUILD:-./build}
WORK=$(mktemp -d)
trap '[ -n "${PEER_PID:-}" ] && kill $PEER_PID 2>/dev/null; rm -rf "$WORK"; '"$BUILD"'/tplc-image unlink /tplc_tc3baccov_$$ 2>/dev/null' EXIT

[ -x "$TPLCC" ] || { echo "SKIP: no tplcc"; exit 77; }
[ -x "$BUILD/tether-plc" ] && [ -x "$BUILD/tether-plc-sim" ] \
    && [ -x "$BUILD/tplc-image" ] && command -v python3 >/dev/null \
    || { echo "SKIP: no build tree or python3"; exit 77; }

pass=0; fail=0
ok()  { pass=$((pass+1)); echo "PASS $1"; }
bad() { fail=$((fail+1)); echo "FAIL $1"; }

python3 tests/compat/bacnet_test_peer.py --seg \
    >"$WORK/peer.log" 2>&1 &
PEER_PID=$!
sleep 0.3   # let the peer bind 47808 before the first datagram

"$TPLCC" build --library --name Tc3_BACnet \
    compat/tc3/tc3_bacnet.st -o "$WORK/tc3_bacnet.tplc" >/dev/null 2>&1 \
    && ok "Tc3_BACnet library" || bad "Tc3_BACnet library"

"$TPLCC" build tests/compat/tc3_bacnet_cov_case.st \
    --lib "$WORK/tc3_bacnet.tplc" \
    -o "$WORK/tc3_bacnet_cov_case.tplc" >/dev/null 2>&1 \
    && ok "consumer build with --lib" \
    || { bad "consumer build with --lib"; \
         echo "== $pass pass, $fail fail"; exit 1; }

{
    for i in $(seq 0 1499); do
        t=$((i * 10000000))
        if [ "$i" -eq 1499 ]; then
            echo "step $i time=$t in 0=00 expect 0=ffff0100"
        else
            echo "step $i time=$t in 0=00"
        fi
    done
} > "$WORK/bacnet_cov.steps"

IMG=/tplc_tc3baccov_$$; CTL="$WORK/bacnet_cov.ctl"
"$BUILD/tether-plc-sim" --image "$IMG" --package "$WORK/tc3_bacnet_cov_case.tplc" \
    --steps "$WORK/bacnet_cov.steps" --plc "$BUILD/tether-plc" \
    --ctl "$CTL" --settle-ms 800 >"$WORK/sim.log" 2>&1
rc=$?
if [ $rc -eq 0 ] && grep -q "all matched" "$WORK/sim.log"; then
    ok "sim replay: listen/cov-sub/notify/cov-conf/who-has/cancel/seg-read/rpm/evt/evtnotif/fd/bbmd"
    grep -q "covsub" "$WORK/peer.log" \
        && grep -q "covnotify" "$WORK/peer.log" \
        && grep -q "covconfnotify" "$WORK/peer.log" \
        && grep -q "covconfack" "$WORK/peer.log" \
        && grep -q "whohas" "$WORK/peer.log" \
        && grep -q "ihave" "$WORK/peer.log" \
        && grep -q "segcomplexack" "$WORK/peer.log" \
        && grep -q "segack" "$WORK/peer.log" \
        && grep -q "rpm specs=" "$WORK/peer.log" \
        && grep -q "evtinfo" "$WORK/peer.log" \
        && grep -q "alarmsum" "$WORK/peer.log" \
        && grep -q "ackalarm" "$WORK/peer.log" \
        && grep -q "evtnotify" "$WORK/peer.log" \
        && grep -q "evtconfnotify" "$WORK/peer.log" \
        && grep -q "evtconfack" "$WORK/peer.log" \
        && grep -q "fwd-evtnotify" "$WORK/peer.log" \
        && grep -q "fwd-evtconf" "$WORK/peer.log" \
        && [ "$(grep -c 'regfd ttl=4' "$WORK/peer.log")" -ge 2 ] \
        && grep -q "bbmdregfd" "$WORK/peer.log" \
        && grep -q "bbmdresult code=0" "$WORK/peer.log" \
        && grep -q "bbmdfdt n=1 self=True" "$WORK/peer.log" \
        && grep -q "bbmdrbdt n=1 entry=True" "$WORK/peer.log" \
        && grep -q "bbmdfwd svc=8" "$WORK/peer.log" \
        && ok "peer saw subscribe/notify/cov-conf-ack/who-has/ihave/seg-ack/rpm/evt/evtnotif/fd/bbmd" \
        || bad "peer log incomplete"
else
    bad "sim replay"
    tail -8 "$WORK/sim.log"
    tail -8 "$WORK/peer.log"
fi

echo "== $pass pass, $fail fail"
[ $fail -eq 0 ]
