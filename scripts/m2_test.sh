#!/usr/bin/env bash
# The M2 runs: two TwinPath nodes in one QNX 8.0 VM, joined by two separate networks, each through
# its own switch (switch.py). Each node's driver runs under its supervisor (tpsup); the status view
# (tpview) serves the page on host port PAGE_PORT.
#   node "relay"   on vtnet1 (LAN A) + vtnet2 (LAN B): the relay app sends trip-channel messages
#   node "breaker" on vtnet3 (LAN A) + vtnet4 (LAN B): the breaker app acts on them
# Runs (default: smoke faults restart):
#   smoke    frames flow through both switches and the status view answers; stops here if not.
#   faults   the counted fault run: LAN A cable cut and restored, LAN B cable cut and restored,
#            switch A reboot (ports dark, then links up but nothing forwarded), then both networks
#            down and back. Nothing may be lost while one network is up.
#   restart  the breaker's TwinPath driver is killed (SIGKILL); its supervisor starts it again,
#            and the breaker holds its safe default meanwhile.
#   demo     for the video: the same faults spaced out (the switch keeps its links up), then the driver killed.
# Needs the VM from vm.sh (which also runs the switches) and the binaries from make.
# Logs go to evidence/m2/<run>/, with a copy of the status view's JSON at each step.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(dirname "$HERE")
OUT=${OUT:-$REPO/evidence/m2}
VMDIR=${VMDIR:-/c/hackathons/qnx-global/_qnx/target/T3-B}
KEY=${KEY:-/c/hackathons/qnx-global/_qnx/target/keys/qnx_ed25519}
SSH_PORT=${SSH_PORT:-9190}
QMP_PORT=${QMP_PORT:-9191}
PAGE_PORT=${PAGE_PORT:-4190}
LAN_PORT=${LAN_PORT:-9192}
EDGE=${EDGE:-"/c/Program Files (x86)/Microsoft/Edge/Application/msedge.exe"}
EDGE_PROFILE=${EDGE_PROFILE:-$VMDIR/edge-profile}
O=(-i "$KEY" -o StrictHostKeyChecking=no -o UserKnownHostsFile="$VMDIR/known_hosts" -o BatchMode=yes
   -o ConnectTimeout=10 -o LogLevel=ERROR)
g() { ssh "${O[@]}" -p "$SSH_PORT" root@127.0.0.1 "$@"; }
link() { python "$HERE/qmp.py" "$QMP_PORT" link "$@"; }
sw() { python "$HERE/switch.py" ctl "$LAN_PORT" "$@"; }
snap() { curl -s -m 3 "http://127.0.0.1:$PAGE_PORT/status.json" > "$OUT/$RUN/view_$1.json" || echo null > "$OUT/$RUN/view_$1.json"; }
shot() {   # a picture of the status view (Edge, headless, throwaway profile)
    [ -x "$EDGE" ] || return 0
    "$EDGE" --headless=new --disable-gpu --no-first-run --no-default-browser-check \
        --user-data-dir="$(cygpath -w "$EDGE_PROFILE")" --window-size=1280,720 --virtual-time-budget=2500 \
        --screenshot="$(cygpath -w "$OUT/$RUN/view_$1.png")" "http://127.0.0.1:$PAGE_PORT/" > /dev/null 2>&1 || true
}
note() {   # host-side event, also written into the guest's event log so both clocks line up
    echo "[host $(date +%H:%M:%S)] $*" | tee -a "$OUT/$RUN/host_events.log"
    g "echo \"[guest \$(date +%H:%M:%S)] HOST: $*\" >> /tmp/tp/events.log" || true
}
begin() { RUN=$1; mkdir -p "$OUT/$RUN"; : > "$OUT/$RUN/host_events.log"; link na1 on nb1 on na2 on nb2 on; sw A on; sw B on; }

start_nodes() {   # $1 = seconds of traffic
    g "cd /tmp/tp; rm -f *.log *.pid
       ./tpsup -p twinpath_relay.pid   -- ./twinpath -n relay   -a vtnet1 -b vtnet2 > twinpath_relay.log 2>&1 &   echo \$! > tpsup_relay.pid
       ./tpsup -p twinpath_breaker.pid -- ./twinpath -n breaker -a vtnet3 -b vtnet4 > twinpath_breaker.log 2>&1 & echo \$! > tpsup_breaker.pid
       sleep 3
       ./breaker -t $(($1 + 6)) > breaker.log 2>&1 & echo \$! > breaker.pid
       sleep 1
       ./relay -t $1 > relay.log 2>&1 & echo \$! > relay.pid"
}

finish() {   # waits for the breaker's last line, stops both supervisors (and so the drivers), collects the logs
    g "cd /tmp/tp; i=0; while [ \$i -lt 240 ] && ! grep -q 'BREAKER DONE' breaker.log; do sleep 1; i=\$((i+1)); done
       kill -TERM \$(cat tpsup_relay.pid) \$(cat tpsup_breaker.pid); sleep 2"
    scp -q -O "${O[@]}" -P "$SSH_PORT" "root@127.0.0.1:/tmp/tp/*.log" "$OUT/$RUN/"
    echo "--- $RUN"
    grep -h -E "RELAY DONE|BREAKER DONE" "$OUT/$RUN"/relay.log "$OUT/$RUN"/breaker.log || true
    grep -h -E "DOWN|UP:|SAFE|RESTORED|GAP|tpsup|driver" "$OUT/$RUN"/twinpath_*.log "$OUT/$RUN"/breaker.log || true
}

run_smoke() {
    begin smoke
    start_nodes 20
    note "smoke: traffic started"
    sleep 8; snap normal; shot normal
    link na2 off; note "smoke: LAN A, the cable to the breaker is cut"
    sleep 3; snap lan_a_cut; shot lan_a_cut
    link na2 on; note "smoke: LAN A cable restored"
    finish
    python -I - "$OUT/$RUN/view_normal.json" <<'PY'
import json, sys
s = json.load(open(sys.argv[1]))
b, k = (s or {}).get("nodes", {}).get("breaker"), (s or {}).get("breaker")
ok = bool(b and k and all(l["rx"] > 0 for l in b["lans"]) and k["delivered"] > 0)
print("smoke:", "frames on both networks and the view answers" if ok else "FAILED",
      [l["rx"] for l in b["lans"]] if b else None, k and k["delivered"])
sys.exit(0 if ok else 1)
PY
}

run_faults() {
    begin faults
    start_nodes 110
    note "traffic started, both networks up"
    sleep 8;  snap start
    sleep 2;  link na2 off;                         note "LAN A: the cable to the breaker is cut"
    sleep 3;  snap lan_a_cut
    sleep 9;  link na2 on;                          note "LAN A: cable restored"
    sleep 10; link nb2 off;                         note "LAN B: the cable to the breaker is cut"
    sleep 3;  snap lan_b_cut
    sleep 9;  link nb2 on;                          note "LAN B: cable restored"
    sleep 10; sw A off; link na1 off na2 off;       note "switch A reboots: its ports go dark"
    sleep 2;  snap switch_a_dark
    sleep 1;  link na1 on na2 on;                   note "switch A booting: links up, nothing forwarded yet"
    sleep 3;  snap switch_a_booting
    sleep 2;  sw A on;                              note "switch A forwarding again"
    sleep 10; link na1 off na2 off nb1 off nb2 off; note "both networks down: all four cables cut"
    sleep 2;  snap both_down
    sleep 2;  link na1 on na2 on nb1 on nb2 on;     note "both networks back"
    sleep 3;  snap after
    finish
}

run_demo() {
    begin demo
    start_nodes 160
    note "demo: traffic started"
    sleep 45; link na2 off;                         note "demo: LAN A cable cut"
    sleep 14; link na2 on;                          note "demo: LAN A cable restored"
    sleep 10; link nb2 off;                         note "demo: LAN B cable cut"
    sleep 12; link nb2 on;                          note "demo: LAN B cable restored"
    sleep 10; sw A off;                             note "demo: switch A reboots (links stay up, nothing forwarded)"
    sleep 14; sw A on;                              note "demo: switch A forwarding again"
    sleep 10; link na1 off na2 off nb1 off nb2 off; note "demo: both networks down"
    sleep 12; link na1 on na2 on nb1 on nb2 on;     note "demo: both networks back"
    sleep 10; g "kill -KILL \$(cat /tmp/tp/twinpath_breaker.pid)"; note "demo: the breaker's TwinPath driver killed (SIGKILL)"
    finish
}

run_restart() {
    begin restart
    start_nodes 30
    note "traffic started, both networks up"
    sleep 10; snap start
    g "kill -KILL \$(cat /tmp/tp/twinpath_breaker.pid)"; snap driver_killed
    note "the breaker's TwinPath driver was killed (SIGKILL)"
    sleep 4;  snap after
    finish
}

mkdir -p "$OUT"
scp -q -O "${O[@]}" -P "$SSH_PORT" "$REPO"/build/x86_64/{twinpath,relay,breaker,tpsup,tpview,test_prp} "$REPO/web/status.html" root@127.0.0.1:/tmp/
g "mkdir -p /tmp/tp; cd /tmp; mv twinpath relay breaker tpsup tpview test_prp status.html /tmp/tp/
   cd /tmp/tp; chmod +x twinpath relay breaker tpsup tpview test_prp
   ./tpview -P 8080 -w /tmp/tp/status.html relay breaker > /tmp/tpview.log 2>&1 &"
g "uname -a; /tmp/tp/test_prp" > "$OUT/test_prp.log" 2>&1 || true
tail -n 1 "$OUT/test_prp.log"
for r in ${*:-smoke faults restart}; do "run_$r"; done
