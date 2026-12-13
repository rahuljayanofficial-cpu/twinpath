#!/usr/bin/env python3
"""One Ethernet switch of the TwinPath test VM: run one process per PRP network, so the two
networks share nothing, not even the program that carries their frames.

Each QEMU dgram NIC sends its frames to its network's switch, which passes them to the other port
of that network. A switch that is off (powered down, or still booting) passes nothing while the
NIC links stay up, so a receiver can only tell from the frames that stop arriving. Nothing flows
between the nodes unless both switches run (vm.sh start starts them).

  switch.py BASE A|B                   run one network's switch (BASE default 9192):
                                         LAN A: NICs on BASE, BASE+1; switch on BASE+4; control BASE+6
                                         LAN B: NICs on BASE+2, BASE+3; switch on BASE+5; control BASE+7
  switch.py ctl BASE A|B on|off|quit   turn a switch on or off, or stop it

Copyright (c) 2026 the TwinPath authors. MIT licence, see LICENSE.
"""
import select
import socket
import sys
import time


def log(msg):
    print(time.strftime("[switch %H:%M:%S] ") + msg, flush=True)


def udp(port, rcvbuf=0):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    if rcvbuf:
        s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, rcvbuf)
    s.bind(("127.0.0.1", port))
    return s


def run(base, name):
    i = "AB".index(name)
    a, b = base + 2 * i, base + 2 * i + 1
    sock, ctl = udp(base + 4 + i, 4 << 20), udp(base + 6 + i)
    peer = {a: b, b: a}
    on, fwd, off_drop, err = True, 0, 0, 0
    if sys.platform == "win32":          # a switch must not wait behind the emulator for the CPU
        import ctypes
        k = ctypes.windll.kernel32
        k.SetPriorityClass(k.GetCurrentProcess(), 0x80)   # HIGH_PRIORITY_CLASS
    log(f"switch {name}: {a}<->{b} through {base + 4 + i}, control on {base + 6 + i}")
    while True:
        ready, _, _ = select.select([sock, ctl], [], [])
        for s in ready:
            try:
                data, (_, port) = s.recvfrom(65535)
            except OSError:          # on Windows, an ICMP "port unreachable" lands here; ignore it
                continue
            if s is ctl:
                cmd = data.decode(errors="replace").strip()
                counts = f"forwarded={fwd} dropped_while_off={off_drop} send_errors={err}"
                if cmd == "quit":
                    log(f"switch {name} stopping ({counts})")
                    ctl.sendto(b"ok", ("127.0.0.1", port))
                    return
                if cmd in ("on", "off"):
                    on = cmd == "on"
                    log(f"switch {name} " + ("ON: forwarding" if on else "OFF: forwarding nothing") + f" ({counts})")
                    ctl.sendto(b"ok", ("127.0.0.1", port))
                else:
                    ctl.sendto(b"?", ("127.0.0.1", port))
                continue
            dst = peer.get(port)
            if dst is None:
                continue
            if not on:
                off_drop += 1
                continue
            try:
                sock.sendto(data, ("127.0.0.1", dst))
                fwd += 1
            except OSError:
                err += 1


def control(base, name, cmd):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.settimeout(3)
    s.sendto(cmd.encode(), ("127.0.0.1", base + 6 + "AB".index(name)))
    try:
        reply = s.recvfrom(64)[0].decode()
    except OSError:
        sys.exit(f"no answer from switch {name}")
    if reply != "ok":
        sys.exit(f"switch {name} did not take: {cmd}")


if __name__ == "__main__":
    if len(sys.argv) == 5 and sys.argv[1] == "ctl":
        control(int(sys.argv[2]), sys.argv[3], sys.argv[4])
    elif len(sys.argv) == 3 and sys.argv[2] in ("A", "B"):
        run(int(sys.argv[1]), sys.argv[2])
    else:
        sys.exit(__doc__)
