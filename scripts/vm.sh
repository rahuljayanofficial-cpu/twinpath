#!/usr/bin/env bash
# Boots the TwinPath test VM (QNX 8.0, x86_64, QEMU) in the foreground; stop it with: vm.sh stop
#   vtnet0         user network, ssh on host port SSH_PORT
#   vtnet1, vtnet2 node "relay":   LAN A, LAN B (same MAC, as PRP requires)
#   vtnet3, vtnet4 node "breaker": LAN A, LAN B
# LAN A and LAN B are two separate QEMU dgram (UDP) links, cut and restored through QMP.
set -euo pipefail
VMDIR=${VMDIR:-/c/hackathons/qnx-global/_qnx/target/T3-B}
BASE=${BASE:-/c/hackathons/qnx-global/_qnx/target/base/output/disk-qemu}
Q=${QEMU_DIR:-/c/hackathons/qnx-global/_qnx/qemu}
SSH_PORT=${SSH_PORT:-9190}
QMP_PORT=${QMP_PORT:-9191}
P=${LAN_PORT:-9192}                     # LAN A uses P and P+1, LAN B uses P+2 and P+3

dg() { echo "dgram,id=$1,local.type=inet,local.host=127.0.0.1,local.port=$2,remote.type=inet,remote.host=127.0.0.1,remote.port=$3"; }

case "${1:-}" in
start)
    mkdir -p "$VMDIR"
    [ -f "$VMDIR/disk" ] || cp "$BASE" "$VMDIR/disk"
    cd "$VMDIR"
    exec "$Q/qemu-system-x86_64.exe" -accel tcg -cpu max -smp 2 -m 512 -display none -serial file:serial.log \
        -drive file=disk,format=raw,if=ide \
        -netdev user,id=n0,hostfwd=tcp::$SSH_PORT-:22 -device virtio-net-pci,netdev=n0 \
        -netdev "$(dg la1 $P $((P + 1)))"       -device virtio-net-pci,netdev=la1,id=na1,mac=52:54:00:50:00:01 \
        -netdev "$(dg lb1 $((P + 2)) $((P + 3)))" -device virtio-net-pci,netdev=lb1,id=nb1,mac=52:54:00:50:00:01 \
        -netdev "$(dg la2 $((P + 1)) $P)"       -device virtio-net-pci,netdev=la2,id=na2,mac=52:54:00:50:00:02 \
        -netdev "$(dg lb2 $((P + 3)) $((P + 2)))" -device virtio-net-pci,netdev=lb2,id=nb2,mac=52:54:00:50:00:02 \
        -object rng-builtin,id=rng0 -device virtio-rng-pci,rng=rng0 \
        -pidfile vm.pid -qmp tcp:127.0.0.1:$QMP_PORT,server=on,wait=off
    ;;
stop)
    python "$(dirname "$0")/qmp.py" "$QMP_PORT" quit || taskkill //PID "$(cat "$VMDIR/vm.pid")" //F
    ;;
*)
    echo "usage: vm.sh start|stop" >&2
    exit 2
    ;;
esac
