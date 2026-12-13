#!/usr/bin/env python3
"""Tiny QMP client for the TwinPath test VM.

    qmp.py PORT link DEVICE on|off [DEVICE on|off ...]   set NIC links (a cable plugged or cut)
    qmp.py PORT quit                                     stop the VM
"""
import json
import socket
import sys


def main(argv):
    if len(argv) < 3:
        sys.exit(__doc__)
    port, cmd, rest = int(argv[1]), argv[2], argv[3:]
    if cmd == "link" and rest and len(rest) % 2 == 0:
        calls = [{"execute": "set_link", "arguments": {"name": d, "up": s == "on"}} for d, s in zip(rest[::2], rest[1::2])]
    elif cmd == "quit":
        calls = [{"execute": "quit"}]
    else:
        sys.exit(__doc__)
    with socket.create_connection(("127.0.0.1", port), timeout=10) as s:
        f = s.makefile("rw")
        json.loads(f.readline())  # greeting
        for c in [{"execute": "qmp_capabilities"}] + calls:
            f.write(json.dumps(c) + "\n")
            f.flush()
            while True:  # skip asynchronous events
                r = json.loads(f.readline())
                if "return" in r or "error" in r:
                    break
            if "error" in r:
                sys.exit("QMP %s: %s" % (c["execute"], r["error"].get("desc")))


if __name__ == "__main__":
    main(sys.argv)
