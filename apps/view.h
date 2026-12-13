/*
 * The breaker's state, published in POSIX shared memory for the status view (tpview).
 * One writer (the breaker's watchdog thread), any number of readers: a sequence lock,
 * odd while the breaker is writing.
 *
 * Copyright (c) 2026 the TwinPath authors. MIT licence, see LICENSE.
 */
#ifndef TWINPATH_VIEW_H
#define TWINPATH_VIEW_H
#include <stdint.h>

#define BREAKER_VIEW_SHM "/twinpath_breaker_view"
#define BV_EVENTS 8
#define BV_EVLEN  128

enum { CAUSE_NONE, CAUSE_QUIET, CAUSE_DRIVER };   /* why the breaker is in its safe default */

struct breaker_view {
    uint32_t seq;
    uint32_t running;                 /* 0 once the breaker has stopped */
    uint64_t up_ms, delivered, dups, late, trips;
    uint64_t lost[3];                 /* never arrived, by what was going on: link OK, networks quiet, driver away */
    uint64_t safe_events[3];          /* safe-default events by cause */
    uint32_t last_sq, tal_ms;
    int32_t  started, safe_cause, breaker_open, ended, driver_ok;
    uint32_t nev;                     /* events so far; the last BV_EVENTS are in ev[] */
    char     ev[BV_EVENTS][BV_EVLEN];
};

#endif
