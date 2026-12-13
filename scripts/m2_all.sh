#!/usr/bin/env bash
# Boots the VM (and its two switches), waits for ssh, runs m2_test.sh with the given runs, stops the VM.
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
VMDIR=${VMDIR:-/c/hackathons/qnx-global/_qnx/target/T3-B}
KEY=${KEY:-/c/hackathons/qnx-global/_qnx/target/keys/qnx_ed25519}
SSH_PORT=${SSH_PORT:-9190}
OUT=${OUT:-$(dirname "$HERE")/evidence/m2}
bash "$HERE/vm.sh" start > /dev/null 2>&1 &
for i in $(seq 1 150); do
    ssh -i "$KEY" -o StrictHostKeyChecking=no -o UserKnownHostsFile="$VMDIR/known_hosts" -o BatchMode=yes \
        -o ConnectTimeout=5 -o LogLevel=ERROR -p "$SSH_PORT" root@127.0.0.1 true 2>/dev/null && break
    sleep 2
done
bash "$HERE/m2_test.sh" "$@"; rc=$?
bash "$HERE/vm.sh" stop; sleep 3
mkdir -p "$OUT"; cp "$VMDIR"/switch_a.log "$VMDIR"/switch_b.log "$OUT/" 2>/dev/null || true
echo "m2_all: exit $rc"
exit $rc
