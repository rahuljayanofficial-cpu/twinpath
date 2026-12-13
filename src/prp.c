/*
 * prp.c - PRP (IEC 62439-3) frame format and duplicate discard.
 *
 * Copyright (c) 2026 the TwinPath authors. MIT licence, see LICENSE.
 */
#include <string.h>
#include "prp.h"

static unsigned eth_hlen(const uint8_t *f, size_t len)
{
    if (len >= PRP_ETH_HLEN + 4 && (unsigned)(f[12] << 8 | f[13]) == PRP_VLAN_TPID)
        return PRP_ETH_HLEN + 4;
    return PRP_ETH_HLEN;
}

size_t prp_add_rct(uint8_t *f, size_t len, uint16_t seq, int lan)
{
    unsigned hlen = eth_hlen(f, len);
    size_t min = PRP_ETH_MIN + (hlen - PRP_ETH_HLEN);
    if (len < min) {
        memset(f + len, 0, min - len);
        len = min;
    }
    /* LSDU size: everything after the MAC header (and VLAN tag), RCT included. */
    unsigned lsdu = (unsigned)(len + PRP_RCT_LEN - hlen) & 0x0FFFu;
    unsigned word = (PRP_LANID(lan) << 12) | lsdu;
    uint8_t *t = f + len;
    t[0] = (uint8_t)(seq >> 8);
    t[1] = (uint8_t)seq;
    t[2] = (uint8_t)(word >> 8);
    t[3] = (uint8_t)word;
    t[4] = (uint8_t)(PRP_SUFFIX >> 8);
    t[5] = (uint8_t)PRP_SUFFIX;
    return len + PRP_RCT_LEN;
}

int prp_parse_rct(const uint8_t *f, size_t len, uint16_t *seq, int *lanid, size_t *inner_len)
{
    if (len < PRP_ETH_HLEN + PRP_RCT_LEN)
        return 0;
    const uint8_t *t = f + len - PRP_RCT_LEN;
    if ((unsigned)(t[4] << 8 | t[5]) != PRP_SUFFIX)
        return 0;
    unsigned word = (unsigned)(t[2] << 8 | t[3]);
    /* A payload that merely ends in 0x88FB is not PRP: the size must match too. */
    if ((word & 0x0FFFu) != ((len - eth_hlen(f, len)) & 0x0FFFu))
        return 0;
    *seq = (uint16_t)(t[0] << 8 | t[1]);
    *lanid = (int)(word >> 12);
    *inner_len = len - PRP_RCT_LEN;
    return 1;
}

static void bit_set(struct prp_window *w, uint16_t s)
{
    unsigned i = s % PRP_WINDOW;
    w->seen[i >> 5] |= 1u << (i & 31);
}

static void bit_clear(struct prp_window *w, uint16_t s)
{
    unsigned i = s % PRP_WINDOW;
    w->seen[i >> 5] &= ~(1u << (i & 31));
}

static int bit_get(const struct prp_window *w, uint16_t s)
{
    unsigned i = s % PRP_WINDOW;
    return (w->seen[i >> 5] >> (i & 31)) & 1u;
}

void prp_window_reset(struct prp_window *w)
{
    memset(w, 0, sizeof *w);
}

int prp_window_forget(struct prp_window *w, uint16_t seq, uint64_t silent_ms)
{
    if (!w->synced || silent_ms <= PRP_ENTRY_FORGET_MS)
        return 0;
    int d = (int16_t)(uint16_t)(seq - w->head);
    if (d >= -PRP_CONTINUE && d <= PRP_CONTINUE)
        return 0;
    prp_window_reset(w);
    return 1;
}

static void start_at(struct prp_window *w, uint16_t seq)
{
    memset(w->seen, 0, sizeof w->seen);
    w->synced = 1;
    w->head = seq;
    bit_set(w, seq);
    w->rej_valid = 0;
    w->both_valid = 0;
}

enum prp_verdict prp_window_check(struct prp_window *w, uint16_t seq, int lan)
{
    if (!w->synced) {
        start_at(w, seq);
        return PRP_FIRST;
    }
    int d = (int16_t)(uint16_t)(seq - w->head);
    if (d > 0) {                                   /* newer than anything seen */
        if ((unsigned)d >= PRP_WINDOW)
            memset(w->seen, 0, sizeof w->seen);
        else
            for (int i = 1; i <= d; i++)
                bit_clear(w, (uint16_t)(w->head + i));
        w->head = seq;
        bit_set(w, seq);
        w->rej_valid = w->both_valid = 0;
        return PRP_FIRST;
    }
    enum prp_verdict v;
    if (d > -(int)PRP_WINDOW) {                    /* inside the window */
        if (!bit_get(w, seq)) {
            bit_set(w, seq);
            w->rej_valid = w->both_valid = 0;
            return PRP_FIRST_LATE;
        }
        v = PRP_DUPLICATE;
    } else {
        v = PRP_STALE;
    }
    /*
     * Normal traffic never has a sequence number rejected on both LANs: one of
     * its two copies was the first. Two consecutive numbers rejected on both
     * LANs, with nothing delivered between them, mean the sender restarted
     * its counter (and its supervision frames were lost): start a new window.
     */
    if (w->rej_valid && w->rej_seq == seq && w->rej_lan != lan) {
        if (w->both_valid && (uint16_t)(w->both_seq + 1) == seq) {
            start_at(w, seq);
            return PRP_FIRST_RESYNC;
        }
        w->both_valid = 1;
        w->both_seq = seq;
    }
    w->rej_valid = 1;
    w->rej_seq = seq;
    w->rej_lan = lan;
    return v;
}

size_t prp_build_supervision(uint8_t *f, const uint8_t mac[6], uint16_t supseq)
{
    static const uint8_t dst[6] = { 0x01, 0x15, 0x4E, 0x00, 0x01, 0x00 };
    memset(f, 0, PRP_ETH_MIN);
    memcpy(f, dst, 6);
    memcpy(f + 6, mac, 6);
    f[12] = (uint8_t)(PRP_SUP_ETHERTYPE >> 8);
    f[13] = (uint8_t)PRP_SUP_ETHERTYPE;
    f[14] = 0;                        /* SupPath 0 (4 bits), SupVersion (12 bits) */
    f[15] = PRP_SUP_VERSION;
    f[16] = (uint8_t)(supseq >> 8);
    f[17] = (uint8_t)supseq;
    f[18] = PRP_SUP_TLV_DD;           /* TLV1: duplicate-discard node, its MAC */
    f[19] = 6;
    memcpy(f + 20, mac, 6);
    f[26] = 0;                        /* TLV0: end */
    f[27] = 0;
    return PRP_ETH_MIN;
}

int prp_parse_supervision(const uint8_t *f, size_t len, uint8_t mac[6], uint16_t *supseq)
{
    if (len < 28 || (unsigned)(f[12] << 8 | f[13]) != PRP_SUP_ETHERTYPE)
        return 0;
    if ((f[18] != 20 && f[18] != 21) || f[19] != 6)
        return 0;
    *supseq = (uint16_t)(f[16] << 8 | f[17]);
    memcpy(mac, f + 20, 6);
    return 1;
}

const char *prp_verdict_name(enum prp_verdict v)
{
    switch (v) {
    case PRP_FIRST:        return "first";
    case PRP_FIRST_LATE:   return "first-late";
    case PRP_FIRST_RESYNC: return "first-resync";
    case PRP_DUPLICATE:    return "duplicate";
    case PRP_STALE:        return "stale";
    }
    return "?";
}
