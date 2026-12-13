/*
 * test_prp - unit tests for the PRP frame format and duplicate discard.
 * Runs on the QNX target (or any C11 host): prints each case and a total.
 *
 * Copyright (c) 2026 the TwinPath authors. MIT licence, see LICENSE.
 */
#include <stdio.h>
#include <string.h>
#include "prp.h"

static int run, failed;

#define EXPECT(cond, what) do { run++; if (!(cond)) { failed++; printf("FAIL  %s (line %d)\n", what, __LINE__); } \
                                else printf("ok    %s\n", what); } while (0)

static enum prp_verdict chk(struct prp_window *w, unsigned seq, int lan)
{
    return prp_window_check(w, (uint16_t)seq, lan);
}

static int is_first(enum prp_verdict v)
{
    return v == PRP_FIRST || v == PRP_FIRST_LATE || v == PRP_FIRST_RESYNC;
}

int main(void)
{
    uint8_t f[PRP_MAX_FRAME];
    uint16_t seq;
    int lanid;
    size_t inner;
    struct prp_window w;

    /* trailer */
    memset(f, 0xEE, sizeof f);
    for (int i = 0; i < 30; i++)
        f[i] = (uint8_t)i;
    f[12] = 0x88;
    f[13] = 0xB5;
    size_t n = prp_add_rct(f, 30, 0xBEEF, PRP_LAN_B);
    EXPECT(n == 66, "short frame padded to 60 octets, then the 6-octet trailer");
    EXPECT(prp_parse_rct(f, n, &seq, &lanid, &inner) && seq == 0xBEEF && lanid == 0xB && inner == 60,
           "trailer read back: sequence, LAN B, length");
    EXPECT(f[30] == 0 && f[59] == 0, "padding is zeros");
    f[63] ^= 0x01;
    EXPECT(!prp_parse_rct(f, n, &seq, &lanid, &inner), "wrong LSDU size: not taken for PRP");
    f[63] ^= 0x01;
    f[65] = 0x00;
    EXPECT(!prp_parse_rct(f, n, &seq, &lanid, &inner), "no 0x88FB suffix: not PRP");

    /* duplicate discard */
    prp_window_reset(&w);
    EXPECT(chk(&w, 100, PRP_LAN_A) == PRP_FIRST, "first copy on A delivered");
    EXPECT(chk(&w, 100, PRP_LAN_B) == PRP_DUPLICATE, "its twin on B dropped");
    EXPECT(chk(&w, 101, PRP_LAN_B) == PRP_FIRST, "next frame first on B delivered");
    EXPECT(chk(&w, 101, PRP_LAN_A) == PRP_DUPLICATE, "its twin on A dropped");

    int delivered = 0, dups = 0;
    for (unsigned s = 102; s < 102 + 1000; s++) {     /* LAN B lags A by 7 frames */
        delivered += is_first(chk(&w, s, PRP_LAN_A));
        if (s >= 109)
            dups += chk(&w, s - 7, PRP_LAN_B) == PRP_DUPLICATE;
    }
    EXPECT(delivered == 1000 && dups == 993, "LAN B 7 frames behind: 1000 delivered once, 993 twins dropped");

    prp_window_reset(&w);
    chk(&w, 10, PRP_LAN_A);
    chk(&w, 12, PRP_LAN_A);
    EXPECT(chk(&w, 11, PRP_LAN_B) == PRP_FIRST_LATE, "out of order first copy delivered late");
    EXPECT(chk(&w, 11, PRP_LAN_A) == PRP_DUPLICATE, "and its twin dropped");
    EXPECT(chk(&w, 12, PRP_LAN_B) == PRP_DUPLICATE, "twin of the newest dropped");

    prp_window_reset(&w);
    delivered = dups = 0;
    for (unsigned s = 65530; s < 65530 + 12; s++) {   /* across the 16-bit wrap */
        delivered += is_first(chk(&w, s & 0xFFFF, PRP_LAN_A));
        dups += chk(&w, s & 0xFFFF, PRP_LAN_B) == PRP_DUPLICATE;
    }
    EXPECT(delivered == 12 && dups == 12, "sequence wrap 65535 -> 0: no loss, no duplicate");

    prp_window_reset(&w);
    chk(&w, 5000, PRP_LAN_A);
    EXPECT(chk(&w, 5000 - PRP_WINDOW, PRP_LAN_B) == PRP_STALE, "older than the window: stale, dropped");
    EXPECT(chk(&w, 5000 - PRP_WINDOW + 1, PRP_LAN_B) == PRP_FIRST_LATE, "just inside the window: delivered");

    prp_window_reset(&w);
    chk(&w, 100, PRP_LAN_A);
    EXPECT(chk(&w, 100 + 5000, PRP_LAN_A) == PRP_FIRST, "jump past the window: delivered");
    EXPECT(chk(&w, 100, PRP_LAN_B) == PRP_STALE, "the old twin after the jump: stale");

    /* one LAN cut: every frame still delivered exactly once */
    prp_window_reset(&w);
    delivered = dups = 0;
    for (unsigned s = 0; s < 3000; s++) {
        int cut = s >= 1000 && s < 2000;           /* LAN A cut for 1000 frames */
        if (!cut)
            delivered += is_first(chk(&w, s, PRP_LAN_A));
        enum prp_verdict v = chk(&w, s, PRP_LAN_B);
        delivered += is_first(v);
        dups += v == PRP_DUPLICATE;
    }
    EXPECT(delivered == 3000 && dups == 2000, "LAN A cut for 1000 of 3000 frames: 3000 delivered once");

    /* sender restarts its counter without supervision frames getting through */
    prp_window_reset(&w);
    for (unsigned s = 1; s <= 3000; s++) {
        chk(&w, s, PRP_LAN_A);
        chk(&w, s, PRP_LAN_B);
    }
    EXPECT(chk(&w, 1, PRP_LAN_A) == PRP_DUPLICATE, "restart: seq 1 again on A looks old");
    EXPECT(chk(&w, 1, PRP_LAN_B) == PRP_DUPLICATE, "restart: and on B");
    EXPECT(chk(&w, 2, PRP_LAN_A) == PRP_DUPLICATE, "restart: seq 2 on A");
    EXPECT(chk(&w, 2, PRP_LAN_B) == PRP_FIRST_RESYNC, "restart: seq 2 on B starts a new window");
    EXPECT(chk(&w, 3, PRP_LAN_A) == PRP_FIRST && chk(&w, 3, PRP_LAN_B) == PRP_DUPLICATE,
           "restart: traffic flows again, twins dropped");

    /* a network that copies frames must not trigger a resync */
    prp_window_reset(&w);
    int resync = 0;
    delivered = 0;
    for (unsigned s = 500; s < 600; s++) {
        enum prp_verdict v[3];
        v[0] = chk(&w, s, PRP_LAN_A);
        v[1] = chk(&w, s, PRP_LAN_A);          /* the copy LAN A made */
        v[2] = chk(&w, s, PRP_LAN_B);
        for (int i = 0; i < 3; i++) {
            delivered += is_first(v[i]);
            resync += v[i] == PRP_FIRST_RESYNC;
        }
    }
    EXPECT(delivered == 100 && resync == 0, "LAN A copying every frame: each delivered once, no resync");

    /* supervision */
    const uint8_t mac[6] = { 0x52, 0x54, 0x00, 0x50, 0x00, 0x01 };
    uint8_t got[6];
    uint16_t ss;
    n = prp_build_supervision(f, mac, 77);
    n = prp_add_rct(f, n, 9, PRP_LAN_A);
    EXPECT(n == 66 && prp_parse_rct(f, n, &seq, &lanid, &inner) && lanid == 0xA, "supervision frame carries a trailer");
    EXPECT(prp_parse_supervision(f, inner, got, &ss) && ss == 77 && memcmp(got, mac, 6) == 0,
           "supervision frame read back: node MAC and number");

    /* EntryForgetTime: a stalled receiver keeps its window, a restarted sender gets a new one. */
    prp_window_reset(&w);
    chk(&w, 500, PRP_LAN_A);
    EXPECT(!prp_window_forget(&w, 500, 450) && chk(&w, 500, PRP_LAN_B) == PRP_DUPLICATE,
           "after 450 ms of silence the twin of the last frame is still a duplicate");
    EXPECT(!prp_window_forget(&w, 40000, 300), "silence shorter than EntryForgetTime keeps the window");
    EXPECT(prp_window_forget(&w, 40000, 600) && is_first(chk(&w, 40000, PRP_LAN_A)),
           "a node silent 600 ms that comes back far from its old numbers gets a new window");

    printf("%s: %d of %d passed\n", failed ? "FAILED" : "PASSED", run - failed, run);
    return failed != 0;
}
