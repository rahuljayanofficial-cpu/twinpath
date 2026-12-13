# TwinPath

**A cut cable or a dead switch loses zero trip commands: every frame travels two networks, and a QNX driver keeps the first copy.**

In a substation or a factory, a protection relay sends trip commands to a circuit breaker over Ethernet. If the one network between them fails (a cut cable, a switch that dies or reboots), the command is late or lost, and a fault that should be cleared in milliseconds is not. The answer the power industry standardised is PRP, the Parallel Redundancy Protocol of IEC 62439-3: send every frame over two independent networks at once, and let the receiver keep the first copy. The QNX 8.0 SDP has no PRP module (we searched its x86_64 target tree).

TwinPath is that driver for QNX 8.0, written on the resource-manager framework. An application writes a frame to `/dev/twinpath/<name>`. TwinPath sends it on LAN A and LAN B with the same sequence number in a PRP trailer. The TwinPath at the other end delivers the first copy once and drops its twin. When one network fails nothing is lost, and TwinPath names the broken network, so it can be repaired before the other one fails too. When both fail, the controller behind it falls back to its safe default and raises an alarm. If the driver itself dies, its supervisor starts it again, and the controller is safe meanwhile.

![The status view, served by tpview from the QNX target, while network A's cable is cut](evidence/m2/smoke/view_lan_a_cut.png)

## What happens when something fails

| Fault | What TwinPath and the controller do |
|---|---|
| One network's cable cut | Frames keep arriving on the other network: nothing lost. The receiving TwinPath names the cut network within a fraction of a second (50 first copies in a row came only on the other network and none on this one for 200 ms). The sending side names it from missing supervision frames. |
| A switch reboots or dies with its links still up | The same: TwinPath does not need a link-down event. It notices the frames that stop arriving. |
| Both networks down | If the sender's own links are down, TwinPath refuses its frames (`write()` returns `EIO`), so the relay knows. The breaker gets no message within the allowed age (500 ms), takes its safe default (the breaker is left to local protection) and raises an alarm. It counts every message that never arrived. |
| A duplicate, a late frame, an old frame | Delivered once, never twice. A late first copy is still delivered (the breaker ignores messages older than its newest). A frame older than the 4096-number window is dropped as stale. |
| The sender restarts | It stays silent 500 ms (NodeRebootInterval) and starts its sequence counter somewhere new. Receivers forget a node that was silent for 400 ms (EntryForgetTime), unless its next frame continues its old numbers: then the receiver was the one that stalled, and a late twin is still dropped. |
| The TwinPath driver dies | Its supervisor `tpsup` starts it again. The breaker's blocked `read()` fails at once, so the breaker goes safe at once, opens the device again until the new driver answers, then carries on. |

## Results (QEMU, QNX 8.0 x86_64; our own counts, from `evidence/m2/`)

**The fault run** (`evidence/m2/faults/`): 110 s of traffic, one message every 10 ms, five faults in a row.

| Fault | What happened (log lines from the target) | Lost |
|---|---|---|
| LAN A: the breaker's cable cut, then restored | The breaker's TwinPath: `LAN A (vtnet3) DOWN: 50 frames in a row arrived only on LAN B, none here for 500 ms`, then `UP`. The relay's TwinPath: `LAN A (vtnet1) DOWN: no PRP frame for 2500 ms`, then `UP`. | 0 |
| LAN B: the breaker's cable cut, then restored | The same for LAN B. | 0 |
| Switch A reboots: ports dark, then links up but nothing forwarded | LAN A named DOWN by both nodes, and UP again once switch A forwards. | 0 |
| Both networks down (all four cables cut), then back | The relay's TwinPath refused 290 messages (`EIO`). The breaker: `SAFE DEFAULT: no message for 500 ms (allowed age) on either network; breaker left to local protection, ALARM raised`, then `LINK RESTORED`, then `GAP: 291 message(s) never arrived ... while both networks were down`. One of those arrived late, so 290 were lost. | 290, all refused at the sender |

Totals for the fault run:
- **Messages:** the relay sent 11,000 messages and TwinPath took 10,710. The breaker acted on 10,709 and got the last one late. It ignored that one, because it was older than its newest.
- **Duplicates and loss:** no duplicates were delivered, and **0 messages were lost while a network was up**.
- **Twins:** the breaker's TwinPath dropped 6,920 twins.
- **Trips:** 26 of 27 trips were carried out. The 27th was sent while both networks were down.
- **Status view:** a copy of its JSON at each step (`view_*.json`) shows the network that was cut named as broken on both sides, and the breaker in its safe default only while both were down.

**The restart run** (`evidence/m2/restart/`): 30 s of traffic, and the breaker's TwinPath driver is killed with SIGKILL.
- `tpsup`: `./twinpath pid ... killed by SIGKILL: starting it again in 200 ms`, then `started again ... (restart 1)`.
- The breaker: `SAFE DEFAULT: TwinPath driver gone (read: No such process)`, then `TwinPath driver back`, then `LINK RESTORED`, then `GAP: 26 message(s) never arrived ... while the driver was away`.
- Counts: 3,000 sent, 2,974 acted on, 26 missed while the driver was away, 0 duplicates, and 0 lost with the link OK.

**The smoke run** (`evidence/m2/smoke/`): 2,000 sent, 2,000 delivered. It also took the status-view pictures.

**The filmed run** (`evidence/video/demo/`, `scripts/m2_test.sh demo`): the run in the video. 160 s of traffic, the same faults spaced out, both networks held down for 12 s, then the breaker's TwinPath driver killed with SIGKILL.
- 16,000 messages issued, and the breaker acted on 14,869.
- **0 lost while a network was up**, and 0 duplicates.
- 1,099 were refused at the sender while both networks were down, and 32 missed while the driver was away.

Unit tests of the PRP core on the target: `PASSED: 30 of 30 passed` (`evidence/m2/test_prp.log`). No timings of QNX itself are claimed. The emulator (QEMU TCG) is slow and uneven, so the runs report counts.

## How it is built

```
relay app ──write()──▶ /dev/twinpath/relay ── twinpath (node "relay") ──┬─ vtnet1 ─ LAN A ─ switch A ─ vtnet3 ─┐
                                                                         └─ vtnet2 ─ LAN B ─ switch B ─ vtnet4 ─┤
breaker app ◀──read()── /dev/twinpath/breaker ◀── twinpath (node "breaker") ◀─────────────────────────────────────┘
      │ shared memory                     /dev/twinpath/*.json
      └──────────────▶ tpview (web server, port 8080) ◀────────┘          tpsup runs each twinpath and restarts it
```

| File | What it is |
|---|---|
| `src/twinpath.c` | The driver: a resource manager, raw frames through io-sock BPF, PRP send and receive, LAN health, counters. |
| `src/prp.c`, `src/prp.h` | The PRP core, OS-independent: trailer, supervision frames, duplicate discard. |
| `apps/relay.c` | The protection relay: a trip-channel message every 10 ms through TwinPath; the command flips between TRIP and CLOSE every 2 s. |
| `apps/breaker.c` | The breaker controller: acts on TRIP and CLOSE, counts missing messages by cause, safe default and alarm. |
| `apps/tpsup.c` | The supervisor: starts a driver, starts it again when it dies. |
| `apps/tpview.c`, `web/status.html` | The status view: both networks' health, the network named as broken, the breaker's state. |
| `apps/trip.h`, `apps/view.h` | The trip-channel message; the breaker's shared-memory state. |
| `tests/test_prp.c` | 30 tests of the PRP core. |
| `scripts/` | `vm.sh` (the QEMU VM), `switch.py` (the two network switches), `qmp.py` (cutting cables), `m1_test.sh`, `m2_test.sh`, `m2_all.sh` (the runs). |

## Evidence of QNX use

All of it runs on QNX 8.0 (x86_64, in QEMU), built with `qcc` from SDP 8.0. The logs in `evidence/` are the programs' own output on the target.

- **Resource manager** (`src/twinpath.c`, `main()`): `dispatch_create()`, `iofunc_func_init()`, `iofunc_attr_init()`, and `resmgr_attach()` for three paths: `/dev/twinpath/<name>` (frames), `<name>.status` (text counters) and `<name>.json` (the same for the status view). Log line: `twinpath/breaker: serving /dev/twinpath/breaker: LAN A=vtnet3 LAN B=vtnet4 ...`.
- **Message passing**:
  - `io_read()` blocks a reader by returning `_RESMGR_NOREPLY`. The receive thread answers it with `MsgReply()` when the next first copy arrives (`deliver()`).
  - `io_write()` takes the frame with `resmgr_msgget()` and `_IO_SET_WRITE_NBYTES()`, and returns `EIO` when neither LAN took it.
  - `io_unblock()` ends a blocked read with `MsgError(EINTR)`.
  - When the driver process dies, the kernel fails the breaker's blocked `read()`. That is how `apps/breaker.c` knows at once (`SAFE DEFAULT: TwinPath driver gone (read: No such process)` in `evidence/m2/restart/breaker.log`: the read fails with `ESRCH`).
- **Priorities**: receive threads at `SCHED_FIFO` 40 (`start_thread()`), the breaker at 30 and its watchdog at 31, the relay at 30. The status view runs at normal priority, below all of them, so serving the page never preempts the drivers or the breaker.
- **io-sock BPF** (`bpf_open()`): `/dev/bpf` with `BIOCSETIF`, `BIOCSETF` (a filter program for the two EtherTypes; io-sock's BPF delivered nothing without one), `BIOCIMMEDIATE`, `BIOCSRTIMEOUT`, `BIOCPROMISC`, `BIOCSHDRCMPLT`. Each LAN has one descriptor for receiving and another for sending, so a blocked read never holds up a write.
- **Processes**: `apps/tpsup.c` starts the driver with `posix_spawnp()` and waits with `waitpid()`. Log line: `[tpsup ...] ./twinpath pid N killed by SIGKILL: starting it again in 200 ms` (`evidence/m2/restart/twinpath_breaker.log`). The image has no SLM running, so TwinPath brings its own supervisor.
- **Shared memory**: the breaker publishes its state with `shm_open()` and `mmap()` under a sequence lock; `tpview` maps it read-only.
- **Clock**: `ClockCycles()` seeds the first sequence number.

**In the video** (1:52, filmed live on the QNX target during `scripts/m2_test.sh demo`; its logs are in `evidence/video/demo/`):
- 0:00: the status view, served by `tpview` from the target, with both networks carrying traffic.
- 0:37: network A's cable is cut. TwinPath names it (`50 frames in a row arrived only on LAN B, none here for 499 ms`), and every message still arrives over network B.
- 0:50: network B's cable is cut. Network B is named, and nothing is lost.
- 1:00: switch A stops forwarding with its links still up. TwinPath names network A from the frames that stop arriving.
- 1:08: both networks are down. The breaker shows `SAFE DEFAULT · ALARM`, and at 1:16 the networks return and the alarm clears.
- 1:35: the breaker's TwinPath driver is killed. The breaker goes safe at once, and `tpsup` starts the driver again.

## PRP (IEC 62439-3): what is implemented

Implemented:
- **Redundancy Control Trailer**, built by `prp_add_rct()` and read by `prp_parse_rct()`:
  - 16-bit sequence number, LanId (0xA or 0xB), 12-bit LSDU size, suffix 0x88FB;
  - frames are padded to 60 octets before the trailer;
  - a trailer is accepted only when both the suffix and the LSDU size match.
- **Sending**: one sequence number per frame, and the same frame with the same source MAC on both LANs (`send_both()`).
- **Duplicate discard**: a window of 4096 sequence numbers per sending node (`prp_window_check()`). The first copy is delivered and its twin dropped; late first copies are delivered; stale frames are dropped; the 16-bit wrap is handled.
- **EntryForgetTime** (400 ms): a node silent that long has its window reset (`prp_window_forget()`). The window is kept if the node's next frame is within 256 of its old numbers, because a stalled receiver must not let a twin through.
- **NodeRebootInterval** (500 ms): the driver stays silent that long after it starts.
- **Supervision frames**, built by `prp_build_supervision()` and read by `prp_parse_supervision()`:
  - sent to 01-15-4E-00-01-00 with EtherType 0x88FB, carrying SupPath/Version, SupSequenceNumber, TLV type 20 with the node's MAC, and TLV0;
  - sent every 1 s by default (`-s`). The standard's LifeCheckInterval default is 2 s.
- **Frames without a trailer**: frames of the application's EtherType without a trailer are delivered as coming from a singly attached node.
- **Wrong-LAN frames** are counted.
- **Per-LAN counters** in `<name>.status` and `<name>.json`.
- **Our own additions**:
  - naming a broken LAN, from the frames that stop arriving and from silence;
  - noticing a sender that restarted its counter: two numbers in a row, each rejected on both LANs, with nothing delivered between them.

Not implemented:
- HSR;
- RedBox (attaching single-network devices) and supervision TLV 30;
- VLAN-tagged frames (the receive filter reads the EtherType at offset 12 only);
- NodeForgetTime aging of the node table (16 nodes; a node is reset only by EntryForgetTime);
- the duplicate-accept test mode;
- the PRP MIB (SNMP);
- the clock-synchronisation profile.

TwinPath expects each node's two interfaces to carry the same MAC, as PRP requires; the test VM sets them so.

## Build (QNX SDP 8.0, qcc 12.2.0, target x86_64)

Open the SDP environment, then run `make`:
- **Windows**: `build.bat` does both. Set `QNX_SDP_ENV` to your `qnxsdp-env.bat`.
- **Linux or macOS**: `source ~/qnx800/qnxsdp-env.sh && make`.

The output goes to `build/x86_64/`: `twinpath`, `relay`, `breaker`, `tpsup`, `tpview`, `test_prp`. Only x86_64 has been built and run.

## Run

**On any QNX 8.0 target with two Ethernet interfaces per node** (as root):

```
tpsup -p /tmp/tp_breaker.pid -- twinpath -n breaker -a <if on LAN A> -b <if on LAN B> &
breaker -t 120 &                              # node 2
tpsup -- twinpath -n relay -a <if A> -b <if B> &
relay -t 110 &                                # node 1
tpview -P 8080 -w status.html relay breaker & # the status view
cat /dev/twinpath/breaker.status              # the counters
```

If both nodes run on one target, like in the test VM, start `tpview` there with both node names.

**The test VM** (Windows host with Git Bash, QEMU 11, the QNX 8.0 x86_64 image from `mkqnximage`):
- `scripts/m2_all.sh` boots the VM, runs `scripts/m2_test.sh` (`smoke`, `faults`, `restart`) and stops the VM.
- `scripts/m2_test.sh demo` is the run filmed for the video. With the page open at `http://127.0.0.1:4190/`, the status view shows each fault as it happens.
- The VM has five virtio NICs: `vtnet0` for ssh (host port 9190) and the status view (host port 4190 to guest 8080); `vtnet1` and `vtnet2` for node "relay"; `vtnet3` and `vtnet4` for node "breaker".
- LAN A and LAN B are two separate QEMU `dgram` (UDP) networks, each through its own switch in `scripts/switch.py`. `vm.sh start` starts the switches; nothing flows between the nodes unless they run.
- Cables are cut with QMP `set_link` (port 9191). Switches are turned off and on with `switch.py ctl`.
- The status view is at `http://127.0.0.1:4190/`.
- The scripts default to this project's paths. Set them for yours:
  - `VMDIR`: where the VM's disk copy and logs live;
  - `BASE`: the mkqnximage disk;
  - `QEMU_DIR`: the folder with `qemu-system-x86_64.exe`;
  - `KEY`: the image's ssh key;
  - `QNX_SDP_ENV`: the SDP environment script;
  - `SSH_PORT`, `QMP_PORT`, `PAGE_PORT`, `LAN_PORT`: the ports.

## Limits

- Both nodes run in one VM. Their frames still leave through separate NICs and cross the host's switches.
- Counts come from QEMU on a laptop, not from substation hardware.

Copyright (c) 2026 the TwinPath authors. MIT licence, see `LICENSE`.
