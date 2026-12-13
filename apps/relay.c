/*
 * relay - a protection relay's trip channel, sent through TwinPath.
 *
 * Every period it writes one state message (GOOSE-style: the current command
 * repeated, with a state number that changes when the command changes and a
 * message number that always increases) to /dev/twinpath/<name>. Every
 * toggle period the command flips between TRIP and CLOSE.
 *
 * Copyright (c) 2026 the TwinPath authors. MIT licence, see LICENSE.
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "trip.h"

static uint64_t t0;

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

int main(int argc, char **argv)
{
    const char *dev = "/dev/twinpath/relay";
    unsigned period = 10, secs = 60, tal = 500, toggle = 2000;
    int c;
    while ((c = getopt(argc, argv, "d:p:t:l:s:")) != -1) {
        switch (c) {
        case 'd': dev = optarg; break;
        case 'p': period = (unsigned)atoi(optarg); break;
        case 't': secs = (unsigned)atoi(optarg); break;
        case 'l': tal = (unsigned)atoi(optarg); break;
        case 's': toggle = (unsigned)atoi(optarg); break;
        default:
            fprintf(stderr, "usage: relay [-d DEV] [-p PERIOD_MS] [-t SECONDS] [-l ALLOWED_AGE_MS] [-s TOGGLE_MS]\n");
            return 2;
        }
    }
    struct sched_param sp = { .sched_priority = 30 };
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    int fd = open(dev, O_WRONLY);
    if (fd < 0) {
        perror(dev);
        return 1;
    }
    t0 = now_ms();
    uint8_t m[TRIP_WIRE_LEN];
    struct trip_msg t = { .type = TRIP_TYPE_STATE, .cmd = TRIP_CMD_CLOSE, .tal_ms = (uint16_t)tal, .st = 1, .sq = 0 };
    uint64_t sent = 0, errs = 0, trips = 0, last_toggle = t0, next_log = t0 + 1000;
    struct timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);
    printf("relay: %u ms period, %u s, allowed age %u ms, command flips every %u ms, via %s\n",
           period, secs, tal, toggle, dev);
    for (;;) {
        uint64_t now = now_ms();
        if (now - t0 >= (uint64_t)secs * 1000u)
            break;
        if (now - last_toggle >= toggle) {
            t.cmd = t.cmd == TRIP_CMD_TRIP ? TRIP_CMD_CLOSE : TRIP_CMD_TRIP;
            t.st++;
            trips += t.cmd == TRIP_CMD_TRIP;
            last_toggle = now;
            printf("[%9.3f] relay: %s sent, state %u\n", (double)(now - t0) / 1000.0,
                   t.cmd == TRIP_CMD_TRIP ? "TRIP" : "CLOSE", t.st);
        }
        t.sq++;
        trip_encode(&t, m);
        if (write(fd, m, sizeof m) == (ssize_t)sizeof m)
            sent++;
        else
            errs++;
        if (now >= next_log) {
            printf("[%9.3f] relay: sent=%llu errors=%llu last_sq=%u trips=%llu\n", (double)(now - t0) / 1000.0,
                   (unsigned long long)sent, (unsigned long long)errs, t.sq, (unsigned long long)trips);
            fflush(stdout);
            next_log += 1000;
        }
        next.tv_nsec += (long)period * 1000000L;
        while (next.tv_nsec >= 1000000000L) {
            next.tv_nsec -= 1000000000L;
            next.tv_sec++;
        }
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
    }
    t.type = TRIP_TYPE_END;             /* a planned end, so the breaker doesn't take it for a loss */
    for (int i = 0; i < 3; i++) {
        t.sq++;
        trip_encode(&t, m);
        if (write(fd, m, sizeof m) != (ssize_t)sizeof m)
            errs++;
    }
    printf("RELAY DONE sent=%llu errors=%llu first_sq=1 last_state_sq=%u trips=%llu (then 3 END messages)\n",
           (unsigned long long)sent, (unsigned long long)errs, t.sq - 3, (unsigned long long)trips);
    return 0;
}
