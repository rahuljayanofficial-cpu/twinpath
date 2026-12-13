# TwinPath

**A cut cable or a dead switch loses zero trip commands: every frame travels two networks, and a QNX driver keeps the first copy.**

TwinPath is a network redundancy driver for QNX 8.0 that follows PRP, the Parallel Redundancy Protocol of IEC 62439-3, for substation and factory controllers. An application writes a frame to `/dev/twinpath/<name>`; TwinPath sends it on two independent Ethernet networks (LAN A and LAN B) with the same sequence number in a PRP trailer. The receiving TwinPath delivers the first copy once and drops its twin. When one network fails, nothing is lost, and TwinPath names the broken network so it can be repaired before the other one fails. QNX 8.0 ships no PRP driver.

Status: milestone 1 (works end to end in QEMU). The full product, docs and video follow.

## How it works
- `src/twinpath.c`: the driver, a QNX resource manager (`resmgr_attach`, `iofunc_*`): `write()` sends a frame on both LANs, `read()` blocks until the next first copy (`_RESMGR_NOREPLY`, then `MsgReply` from the receive thread), `/dev/twinpath/<name>.status` gives the counters. Raw frames go through io-sock's BPF, one descriptor per LAN for receiving and one for sending, with a BPF filter program. Receive threads run at SCHED_FIFO priority 40.
- `src/prp.c`: the PRP trailer (sequence number, LAN id, LSDU size, suffix 0x88FB), supervision frames, and duplicate discard: a 4096-number window per sending node, so a duplicate is never delivered twice, a late first copy is still delivered, and a frame older than the window is dropped as stale. A sender that restarts its counter is recognised.
- Naming a broken LAN: when 50 first copies in a row came only on the other LAN and this one has been silent for 200 ms, or a LAN has carried nothing (not even supervision frames, sent every second) for 2.5 s.
- `apps/relay.c` and `apps/breaker.c`: a protection relay that sends a trip-channel state message every 10 ms (the command flips between TRIP and CLOSE every 2 s), and a breaker controller that acts on it, counts missing messages and, when no message arrives within the allowed age (500 ms here), falls back to its safe default and raises an alarm.

## Build (QNX SDP 8.0, qcc 12.2.0, target x86_64)
    source ~/qnx800/qnxsdp-env.sh && make          # Linux or macOS host
    build.bat                                       # Windows host (set QNX_SDP_ENV to your qnxsdp-env.bat)
Output: `build/x86_64/twinpath`, `relay`, `breaker`, `test_prp`.

## Run the test (QEMU, QNX 8.0 x86_64 image from mkqnximage)
`scripts/vm.sh start` boots one QNX 8.0 VM with five virtio NICs: `vtnet0` for ssh, and two PRP nodes, "relay" (`vtnet1` on LAN A, `vtnet2` on LAN B) and "breaker" (`vtnet3`, `vtnet4`). LAN A and LAN B are two separate QEMU `dgram` (UDP) networks. `scripts/m1_test.sh` copies the binaries, runs the unit tests, then two runs, cutting cables with QMP `set_link`:
- **one-lan**: 60 s of traffic; LAN A cut for about 13 s, restored; LAN B cut for about 13 s, restored.
- **both-lans**: 30 s of traffic; both cut for about 5 s.

## Results (evidence/m1, our own counts)
| run | relay sent | breaker delivered | lost | duplicates delivered | networks named |
|---|---|---|---|---|---|
| one-lan | 6000 | 6000, each once | 0 | 0 | LAN A DOWN then UP; LAN B DOWN then UP (both nodes) |
| both-lans | 2720 (280 refused: neither LAN up) | 2720 | 280, the refused ones | 0 | both DOWN, then UP; breaker: SAFE DEFAULT, ALARM, LINK RESTORED |

Unit tests on the target: `PASSED: 27 of 27 passed` (evidence/m1/test_prp.log).

Copyright (c) 2026 the TwinPath authors. MIT licence.
