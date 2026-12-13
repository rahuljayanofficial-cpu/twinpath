/*
 * prp.h - PRP (IEC 62439-3 Parallel Redundancy Protocol) frame format and
 * duplicate discard, with no operating-system dependencies so that the same
 * code runs in the driver and in the unit tests.
 *
 * Copyright (c) 2026 the TwinPath authors. MIT licence, see LICENSE.
 */
#ifndef TWINPATH_PRP_H
#define TWINPATH_PRP_H

#include <stddef.h>
#include <stdint.h>

#define PRP_SUFFIX          0x88FBu  /* last two octets of every PRP frame */
#define PRP_RCT_LEN         6u       /* Redundancy Control Trailer: SeqNr, LanId+LSDUsize, suffix */
#define PRP_ETH_HLEN        14u
#define PRP_VLAN_TPID       0x8100u
#define PRP_ETH_MIN         60u      /* minimum Ethernet frame without FCS */
#define PRP_MAX_FRAME       1536u
#define PRP_LAN_A           0
#define PRP_LAN_B           1
#define PRP_LANID(lan)      ((lan) == PRP_LAN_A ? 0xAu : 0xBu)
#define PRP_LAN_NAME(lan)   ((lan) == PRP_LAN_A ? 'A' : 'B')
#define PRP_SUP_ETHERTYPE   0x88FBu  /* supervision frames */
#define PRP_SUP_TLV_DD      20u      /* TLV type: node in duplicate-discard mode */
#define PRP_SUP_VERSION     1u
#define PRP_WINDOW          4096u    /* sequence numbers remembered per sender; divides 65536 */
#define PRP_NODE_REBOOT_MS  500    /* NodeRebootInterval: a (re)started node stays silent this long */
#define PRP_ENTRY_FORGET_MS 400u     /* IEC 62439-3 EntryForgetTime */

/* What the duplicate-discard window decides for one received frame. */
enum prp_verdict {
    PRP_FIRST = 0,     /* first copy: deliver it */
    PRP_FIRST_LATE,    /* first copy, arrived after newer frames: deliver it */
    PRP_FIRST_RESYNC,  /* the sender restarted its counter: new window, deliver it */
    PRP_DUPLICATE,     /* twin of a frame already delivered: drop it */
    PRP_STALE          /* older than the window: drop it, never deliver late */
};

/* Duplicate-discard state for one sending node. */
struct prp_window {
    int      synced;
    uint16_t head;                    /* newest sequence number accepted */
    uint32_t seen[PRP_WINDOW / 32];   /* bit (seq % PRP_WINDOW) set: seq accepted, for seq in (head-PRP_WINDOW, head] */
    int      rej_valid;               /* the last rejected frame (duplicate or stale) */
    uint16_t rej_seq;
    int      rej_lan;
    int      both_valid;              /* the last sequence number rejected on both LANs */
    uint16_t both_seq;
};

/* Pads the frame to the Ethernet minimum, then appends the RCT for `lan`.
 * `frame` needs room for len + 60 + PRP_RCT_LEN octets. Returns the new length. */
size_t prp_add_rct(uint8_t *frame, size_t len, uint16_t seq, int lan);

/* Returns 1 if the frame ends in a valid RCT (suffix and LSDU size both match),
 * with its sequence number, LAN id (0xA or 0xB) and the length without the RCT. */
int prp_parse_rct(const uint8_t *frame, size_t len, uint16_t *seq, int *lanid, size_t *inner_len);

void prp_window_reset(struct prp_window *w);

/* EntryForgetTime: forgets the window of a node that was silent longer than PRP_ENTRY_FORGET_MS,
   so a restarted node is not taken for an old one; returns 1 if it did. A frame within
   PRP_CONTINUE of the old head continues the old numbering (the receiver stalled, the sender did
   not restart), so the window is kept and a late twin is still recognised. */
#define PRP_CONTINUE 256
int prp_window_forget(struct prp_window *w, uint16_t seq, uint64_t silent_ms);

/* Classifies a frame with sequence number `seq` received on `lan`. */
enum prp_verdict prp_window_check(struct prp_window *w, uint16_t seq, int lan);

/* Builds a PRP supervision frame (60 octets, without RCT) for node `mac`. */
size_t prp_build_supervision(uint8_t *frame, const uint8_t mac[6], uint16_t supseq);

/* Returns 1 for a supervision frame, with the node's MAC and supervision sequence number. */
int prp_parse_supervision(const uint8_t *frame, size_t len, uint8_t mac[6], uint16_t *supseq);

const char *prp_verdict_name(enum prp_verdict v);

#endif
