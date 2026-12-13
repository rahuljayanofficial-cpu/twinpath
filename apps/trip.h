/*
 * trip.h - the trip-channel message the relay sends and the breaker acts on.
 * Written to TwinPath as: destination MAC (6), EtherType (2), message (16).
 *
 * Copyright (c) 2026 the TwinPath authors. MIT licence, see LICENSE.
 */
#ifndef TWINPATH_TRIP_H
#define TWINPATH_TRIP_H

#include <stdint.h>
#include <string.h>

#define TRIP_ETHERTYPE 0x88B5u          /* IEEE 802 local experimental EtherType 1 */
#define TRIP_MSG_LEN   16u
#define TRIP_WIRE_LEN  (8u + TRIP_MSG_LEN)
#define TRIP_CMD_CLOSE 0u
#define TRIP_CMD_TRIP  1u
#define TRIP_TYPE_STATE 1u
#define TRIP_TYPE_END   2u              /* planned end of the session: not a loss */

struct trip_msg {
    uint8_t  type;      /* TRIP_TYPE_STATE or TRIP_TYPE_END */
    uint8_t  cmd;       /* TRIP_CMD_CLOSE or TRIP_CMD_TRIP */
    uint16_t tal_ms;    /* allowed age: the receiver goes safe if nothing newer arrives in time */
    uint32_t st;        /* state number: changes when the command changes */
    uint32_t sq;        /* message number: +1 on every message */
};

/* The GOOSE multicast range of IEC 61850; our payload is not GOOSE encoded. */
static const uint8_t TRIP_DST[6] = { 0x01, 0x0C, 0xCD, 0x01, 0x00, 0x01 };

static inline void trip_encode(const struct trip_msg *t, uint8_t *w)
{
    memcpy(w, TRIP_DST, 6);
    w[6] = (uint8_t)(TRIP_ETHERTYPE >> 8);
    w[7] = (uint8_t)TRIP_ETHERTYPE;
    uint8_t *p = w + 8;
    memcpy(p, "TWP1", 4);
    p[4] = t->type ? t->type : TRIP_TYPE_STATE;
    p[5] = t->cmd;
    p[6] = (uint8_t)(t->tal_ms >> 8);
    p[7] = (uint8_t)t->tal_ms;
    for (int i = 0; i < 4; i++) {
        p[8 + i] = (uint8_t)(t->st >> (24 - 8 * i));
        p[12 + i] = (uint8_t)(t->sq >> (24 - 8 * i));
    }
}

/* Decodes a frame as TwinPath delivers it (Ethernet header first). Returns 1 if it is ours. */
static inline int trip_decode(const uint8_t *f, size_t len, struct trip_msg *t)
{
    if (len < 14 + TRIP_MSG_LEN || (unsigned)(f[12] << 8 | f[13]) != TRIP_ETHERTYPE)
        return 0;
    const uint8_t *p = f + 14;
    if (memcmp(p, "TWP1", 4) != 0 || (p[4] != TRIP_TYPE_STATE && p[4] != TRIP_TYPE_END))
        return 0;
    t->type = p[4];
    t->cmd = p[5];
    t->tal_ms = (uint16_t)(p[6] << 8 | p[7]);
    t->st = t->sq = 0;
    for (int i = 0; i < 4; i++) {
        t->st = t->st << 8 | p[8 + i];
        t->sq = t->sq << 8 | p[12 + i];
    }
    return 1;
}

#endif
