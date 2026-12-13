#!/usr/bin/env python3
"""Two Ethernet switches for the TwinPath test VM, one per PRP network.

Each QEMU dgram NIC sends its frames to its network's switch, which passes them to
the other port of that network. A switch that is off (powered down, or still booting)
passes nothing while the NIC links stay up, so a receiver can only tell from the
frames that stop arriving. Nothing flows between the nodes unless this is running.

  switch.py [BASE]                  run both switches (BASE default 9192):
                                      LAN A: NICs on BASE and BASE+1, switch on BASE+4
                                      LAN B: NICs on BASE+2 and BASE+3, switch on BASE+5
                                      control on BASE+6 (UDP, 127.0.0.1 only)
  switch.py ctl BASE A|B on|off     turn one switch on or off
  switch.py ctl BASE quit           stop both switches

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


def run(base):
    lans = {}
    for i, name in enumerate("AB"):
        a, b = base + 2 * i, base + 2 * i + 1
        lans[name] = {"sock": udp(base + 4 + i, 4 << 20), "peer": {a: b, b: a}, "on": True,
                      "fwd": 0, "off_drop": 0, "err": 0}
    ctl = udp(base + 6)
    by_sock = {l["sock"]: name for name, l in lans.items()}
    socks = [l["sock"] for l in lans.values()] + [ctl]
    log(f"LAN A: {base}<->{base + 1} through {base + 4}; LAN B: {base + 2}<->{base + 3} through {base + 5}; "
        f"control on {base + 6}")

    def counts():
        return "; ".join(f"LAN {n}: forwarded={l['fwd']} dropped_while_off={l['off_drop']} send_errors={l['err']}"
                         for n, l in lans.items())

    while True:
        ready, _, _ = select.select(socks, [], [])
        for s in ready:
            try:
                data, (_, port) = s.recvfrom(65535)
            except OSError:          # on Windows, an ICMP "port unreachable" lands here; ignore it
                continue
            if s is ctl:
                cmd = data.decode(errors="replace").split()
                if cmd == ["quit"]:
                    log("stopping: " + counts())
                    ctl.sendto(b"ok", ("127.0.0.1", port))
                    return
                if len(cmd) == 2 and cmd[0] in lans and cmd[1] in ("on", "off"):
                    l = lans[cmd[0]]
                    l["on"] = cmd[1] == "on"
                    log(f"switch {cmd[0]} " + ("ON: forwarding" if l["on"] else "OFF: forwarding nothing")
                        + " (" + counts() + ")")
                    ctl.sendto(b"ok", ("127.0.0.1", port))
                else:
                    ctl.sendto(b"?", ("127.0.0.1", port))
                continue
            l = lans[by_sock[s]]
            dst = l["peer"].get(port)
            if dst is None:
                continue
            if not l["on"]:
                l["off_drop"] += 1
                continue
            try:
                s.sendto(data, ("127.0.0.1", dst))
                l["fwd"] += 1
            except OSError:
                l["err"] += 1


def control(base, args):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.settimeout(3)
    s.sendto(" ".join(args).encode(), ("127.0.0.1", base + 6))
    try:
        reply = s.recvfrom(64)[0].decode()
    except OSError:
        sys.exit("no answer from the switches")
    if reply != "ok":
        sys.exit("the switches did not take: " + " ".join(args))


if __name__ == "__main__":
    if len(sys.argv) > 1 and sys.argv[1] == "ctl":
        control(int(sys.argv[2]), sys.argv[3:])
    else:
        run(int(sys.argv[1]) if len(sys.argv) > 1 else 9192)
