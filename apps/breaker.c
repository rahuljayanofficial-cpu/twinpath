/*
 * breaker - the circuit-breaker controller at the receiving end of the trip
 * channel. It reads messages from TwinPath, opens the breaker on TRIP and
 * closes it on CLOSE, and counts any message that never arrived. If no
 * message arrives within the allowed age the sender set, it falls back to
 * its safe default (local protection keeps the breaker) and raises an alarm.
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

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t t0, last_rx, delivered, lost, dups, late, trips, safe_events, other;
static uint32_t seen[4096 / 32];       /* message numbers received, for the last 4096 */
static uint32_t first_sq, last_sq, last_st;
static unsigned tal_ms = 500, secs = 70;
static int started, link_ok, breaker_open, ended;

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

#define LOG(...) do { printf("[%9.3f] breaker: ", (double)(now_ms() - t0) / 1000.0); printf(__VA_ARGS__); \
                      putchar('\n'); fflush(stdout); } while (0)

static void final_line(void)
{
    printf("BREAKER DONE delivered=%llu lost=%llu dups=%llu late_ignored=%llu first_sq=%u last_sq=%u trips=%llu "
           "safe_events=%llu breaker=%s\n",
           (unsigned long long)delivered, (unsigned long long)lost, (unsigned long long)dups,
           (unsigned long long)late, first_sq, last_sq,
           (unsigned long long)trips, (unsigned long long)safe_events, breaker_open ? "OPEN" : "CLOSED");
    fflush(stdout);
}

/* Watches the allowed age and ends the run. */
static void *watch_main(void *arg)
{
    (void)arg;
    uint64_t next_log = now_ms() + 1000;
    for (;;) {
        struct timespec ts = { 0, 5 * 1000000L };
        nanosleep(&ts, NULL);
        uint64_t now = now_ms();
        pthread_mutex_lock(&mu);
        if (started && link_ok && !ended && now - last_rx > tal_ms) {
            link_ok = 0;
            safe_events++;
            LOG("SAFE DEFAULT: no message for %u ms (allowed age): both networks quiet; "
                "breaker left to local protection, ALARM raised", tal_ms);
        }
        if (now >= next_log) {
            LOG("delivered=%llu lost=%llu dups=%llu trips=%llu link=%s breaker=%s", (unsigned long long)delivered,
                (unsigned long long)lost, (unsigned long long)dups, (unsigned long long)trips,
                link_ok ? "OK" : "SAFE", breaker_open ? "OPEN" : "CLOSED");
            next_log += 1000;
        }
        if (now - t0 >= (uint64_t)secs * 1000u) {
            final_line();
            exit(0);
        }
        pthread_mutex_unlock(&mu);
    }
    return NULL;
}

int main(int argc, char **argv)
{
    const char *dev = "/dev/twinpath/breaker";
    int c;
    while ((c = getopt(argc, argv, "d:t:")) != -1) {
        switch (c) {
        case 'd': dev = optarg; break;
        case 't': secs = (unsigned)atoi(optarg); break;
        default:
            fprintf(stderr, "usage: breaker [-d DEV] [-t SECONDS]\n");
            return 2;
        }
    }
    t0 = now_ms();
    int fd = open(dev, O_RDONLY);
    if (fd < 0) {
        perror(dev);
        return 1;
    }
    struct sched_param sp = { .sched_priority = 31 };
    pthread_attr_t a;
    pthread_t th;
    pthread_attr_init(&a);
    pthread_attr_setinheritsched(&a, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&a, SCHED_FIFO);
    pthread_attr_setschedparam(&a, &sp);
    pthread_create(&th, &a, watch_main, NULL);
    sp.sched_priority = 30;
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    LOG("listening on %s for %u s", dev, secs);

    uint8_t f[1600];
    struct trip_msg t;
    for (;;) {
        ssize_t n = read(fd, f, sizeof f);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            LOG("read: %s", strerror(errno));
            sleep(1);
            continue;
        }
        pthread_mutex_lock(&mu);
        if (!trip_decode(f, (size_t)n, &t)) {
            other++;
            pthread_mutex_unlock(&mu);
            continue;
        }
        uint64_t now = now_ms();
        tal_ms = t.tal_ms;
        if (!started) {
            started = link_ok = 1;
            first_sq = t.sq;
            last_sq = t.sq - 1;
            last_st = t.st;
            breaker_open = t.cmd == TRIP_CMD_TRIP;
            LOG("first message: sq=%u state=%u %s", t.sq, t.st, breaker_open ? "TRIP" : "CLOSE");
        } else if (!link_ok) {
            link_ok = 1;
            LOG("LINK RESTORED after %llu ms: messages arriving again", (unsigned long long)(now - last_rx));
        }
        last_rx = now;
        if (t.sq == last_sq || (int32_t)(t.sq - last_sq) < 0) {
            unsigned b = t.sq % 4096;
            if (last_sq - t.sq < 4096 && (seen[b / 32] >> (b % 32) & 1)) {
                dups++;                 /* TwinPath must never deliver one twice: counted to show it */
                LOG("DUPLICATE message sq=%u", t.sq);
            } else {
                late++;                 /* arrived after newer ones: too old to act on */
                if (lost)
                    lost--;
                seen[b / 32] |= 1u << (b % 32);
                LOG("late message sq=%u (newest %u): ignored, no longer counted as lost", t.sq, last_sq);
            }
            pthread_mutex_unlock(&mu);
            continue;
        }
        for (uint32_t s = last_sq + 1; s != t.sq + 1; s++) {   /* mark this one, clear the skipped */
            unsigned b = s % 4096;
            if (s == t.sq)
                seen[b / 32] |= 1u << (b % 32);
            else
                seen[b / 32] &= ~(1u << (b % 32));
        }
        if (t.sq != last_sq + 1) {
            lost += t.sq - last_sq - 1;
            LOG("GAP: %u message(s) never arrived (sq %u..%u)", t.sq - last_sq - 1, last_sq + 1, t.sq - 1);
        }
        last_sq = t.sq;
        if (t.type == TRIP_TYPE_END) {
            if (!ended)
                LOG("relay ended the session (planned): no more messages expected");
            ended = 1;
            pthread_mutex_unlock(&mu);
            continue;
        }
        delivered++;
        if (t.st != last_st) {
            last_st = t.st;
            if (t.cmd == TRIP_CMD_TRIP) {
                trips++;
                breaker_open = 1;
                LOG("TRIP received (state %u): breaker OPEN", t.st);
            } else {
                breaker_open = 0;
                LOG("CLOSE received (state %u): breaker CLOSED", t.st);
            }
        }
        pthread_mutex_unlock(&mu);
    }
}
