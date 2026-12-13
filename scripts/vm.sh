#!/usr/bin/env bash
# Boots the TwinPath test VM (QNX 8.0, x86_64, QEMU) in the foreground; stop it with: vm.sh stop
#   vtnet0         user network, ssh on host port SSH_PORT
#   vtnet1, vtnet2 node "relay":   LAN A, LAN B (same MAC, as PRP requires)
#   vtnet3, vtnet4 node "breaker": LAN A, LAN B
# LAN A and LAN B are two separate QEMU dgram (UDP) networks, each through its own switch (switch.py,
# started here): cables are cut and restored through QMP, switches turned off and on with switch.py ctl.
# The status view (tpview, guest port 8080) is forwarded to host port PAGE_PORT.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
VMDIR=${VMDIR:-/c/hackathons/qnx-global/_qnx/target/T3-B}
BASE=${BASE:-/c/hackathons/qnx-global/_qnx/target/base/output/disk-qemu}
Q=${QEMU_DIR:-/c/hackathons/qnx-global/_qnx/qemu}
SSH_PORT=${SSH_PORT:-9190}
QMP_PORT=${QMP_PORT:-9191}
PAGE_PORT=${PAGE_PORT:-4190}
P=${LAN_PORT:-9192}                     # NICs: LAN A P, P+1; LAN B P+2, P+3. Switches: P+4, P+5; their control P+6, P+7

dg() { echo "dgram,id=$1,local.type=inet,local.host=127.0.0.1,local.port=$2,remote.type=inet,remote.host=127.0.0.1,remote.port=$3"; }

case "${1:-}" in
start)
    mkdir -p "$VMDIR"
    [ -f "$VMDIR/disk" ] || cp "$BASE" "$VMDIR/disk"
    cd "$VMDIR"
    python "$HERE/switch.py" "$P" A > switch_a.log 2>&1 &
    python "$HERE/switch.py" "$P" B > switch_b.log 2>&1 &
    exec "$Q/qemu-system-x86_64.exe" -accel tcg -cpu max -smp 2 -m 512 -display none -serial file:serial.log \
        -drive file=disk,format=raw,if=ide \
        -netdev user,id=n0,hostfwd=tcp::$SSH_PORT-:22,hostfwd=tcp::$PAGE_PORT-:8080 -device virtio-net-pci,netdev=n0 \
        -netdev "$(dg la1 $P $((P + 4)))"       -device virtio-net-pci,netdev=la1,id=na1,mac=52:54:00:50:00:01 \
        -netdev "$(dg lb1 $((P + 2)) $((P + 5)))" -device virtio-net-pci,netdev=lb1,id=nb1,mac=52:54:00:50:00:01 \
        -netdev "$(dg la2 $((P + 1)) $((P + 4)))"       -device virtio-net-pci,netdev=la2,id=na2,mac=52:54:00:50:00:02 \
        -netdev "$(dg lb2 $((P + 3)) $((P + 5)))" -device virtio-net-pci,netdev=lb2,id=nb2,mac=52:54:00:50:00:02 \
        -object rng-builtin,id=rng0 -device virtio-rng-pci,rng=rng0 \
        -pidfile vm.pid -qmp tcp:127.0.0.1:$QMP_PORT,server=on,wait=off
    ;;
stop)
    python "$HERE/switch.py" ctl "$P" A quit || true
    python "$HERE/switch.py" ctl "$P" B quit || true
    python "$HERE/qmp.py" "$QMP_PORT" quit || taskkill //PID "$(cat "$VMDIR/vm.pid")" //F
    ;;
*)
    echo "usage: vm.sh start|stop" >&2
    exit 2
    ;;
esac
