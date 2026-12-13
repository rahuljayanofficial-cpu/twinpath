#!/usr/bin/env bash
# The M1 run: two TwinPath nodes in one QNX 8.0 VM, joined by two separate QEMU networks.
#   node "relay"   on vtnet1 (LAN A) + vtnet2 (LAN B): the relay app sends trip-channel messages
#   node "breaker" on vtnet3 (LAN A) + vtnet4 (LAN B): the breaker app acts on them
# Run one-lan:   LAN A cut, restored, then LAN B cut, restored: nothing may be lost.
# Run both-lans: both cut at once: the breaker must fall back to its safe default and alarm.
# Needs the VM from vm.sh and the binaries from make. Logs go to evidence/m1/<run>/.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(dirname "$HERE")
OUT=${OUT:-$REPO/evidence/m1}
VMDIR=${VMDIR:-/c/hackathons/qnx-global/_qnx/target/T3-B}
KEY=${KEY:-/c/hackathons/qnx-global/_qnx/target/keys/qnx_ed25519}
SSH_PORT=${SSH_PORT:-9190}
QMP_PORT=${QMP_PORT:-9191}
O=(-i "$KEY" -o StrictHostKeyChecking=no -o UserKnownHostsFile="$VMDIR/known_hosts" -o BatchMode=yes
   -o ConnectTimeout=10 -o LogLevel=ERROR)
g() { ssh "${O[@]}" -p "$SSH_PORT" root@127.0.0.1 "$@"; }
link() { python "$HERE/qmp.py" "$QMP_PORT" link "$@"; }

note() {   # host-side event, also written into the guest's event log so both clocks line up
    echo "[host $(date +%H:%M:%S)] $*" | tee -a "$OUT/$RUN/host_events.log"
    g "echo \"[guest \$(date +%H:%M:%S)] HOST: $*\" >> /tmp/tp/events.log" || true
}

start_nodes() {   # $1 = seconds of traffic
    g "mkdir -p /tmp/tp; cd /tmp/tp; rm -f *.log *.pid
       ./twinpath -n relay   -a vtnet1 -b vtnet2 > twinpath_relay.log 2>&1 &   echo \$! > twinpath_relay.pid
       ./twinpath -n breaker -a vtnet3 -b vtnet4 > twinpath_breaker.log 2>&1 & echo \$! > twinpath_breaker.pid
       sleep 3
       ./breaker -t $(($1 + 6)) > breaker.log 2>&1 & echo \$! > breaker.pid
       sleep 1
       ./relay -t $1 > relay.log 2>&1 & echo \$! > relay.pid"
}

finish() {
    sleep 7
    g "cd /tmp/tp; kill -TERM \$(cat twinpath_relay.pid) \$(cat twinpath_breaker.pid); sleep 1; ls"
    scp -q -O "${O[@]}" -P "$SSH_PORT" "root@127.0.0.1:/tmp/tp/*.log" "$OUT/$RUN/"
    echo "--- $RUN"
    grep -h -E "RELAY DONE|BREAKER DONE" "$OUT/$RUN"/relay.log "$OUT/$RUN"/breaker.log
    grep -h -E "DOWN|UP:|SAFE|RESTORED|GAP" "$OUT/$RUN"/*.log | grep -v "^\[host" || true
}

mkdir -p "$OUT"
scp -q -O "${O[@]}" -P "$SSH_PORT" "$REPO"/build/x86_64/{twinpath,relay,breaker,test_prp} root@127.0.0.1:/tmp/
g "mkdir -p /tmp/tp; cd /tmp; mv twinpath relay breaker test_prp /tmp/tp/; cd /tmp/tp; chmod +x twinpath relay breaker test_prp
   uname -a; ifconfig vtnet1 | grep -E 'ether|flags'; ./test_prp" > "$OUT/test_prp.log" 2>&1 || true
tail -1 "$OUT/test_prp.log"

RUN=one-lan; mkdir -p "$OUT/$RUN"; : > "$OUT/$RUN/host_events.log"
link na1 on nb1 on na2 on nb2 on
start_nodes 60
note "traffic started, both LANs up"
sleep 10; link na1 off na2 off; note "LAN A cable cut"
sleep 12; link na1 on na2 on;   note "LAN A cable restored"
sleep 10; link nb1 off nb2 off; note "LAN B cable cut"
sleep 12; link nb1 on nb2 on;   note "LAN B cable restored"
sleep 14; finish

RUN=both-lans; mkdir -p "$OUT/$RUN"; : > "$OUT/$RUN/host_events.log"
start_nodes 30
note "traffic started, both LANs up"
sleep 10; link na1 off na2 off nb1 off nb2 off; note "LAN A and LAN B cut"
sleep 4;  link na1 on na2 on nb1 on nb2 on;     note "LAN A and LAN B restored"
sleep 14; finish
