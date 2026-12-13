/*
 * breaker - the circuit-breaker controller at the receiving end of the trip
 * channel. It reads messages from TwinPath, opens the breaker on TRIP and
 * closes it on CLOSE, and counts any message that never arrived. If no
 * message arrives within the allowed age the sender set, it falls back to
 * its safe default (local protection keeps the breaker) and raises an alarm.
 * If the TwinPath driver itself goes away, it does the same at once and opens
 * the device again until the restarted driver answers.
 *
 * Messages that never arrived are counted by what was going on when they went
 * missing: the link OK (that must stay 0), both networks quiet, or the driver away. A gap found
 * within a second of the link coming back belongs to that outage: the first messages after it can
 * be older ones still on their way, so the gap may only show a few messages later.
 * The state is published in shared memory (view.h) for the status view.
 *
 * Copyright (c) 2026 the TwinPath authors. MIT licence, see LICENSE.
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include "trip.h"
#include "view.h"

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t t0, last_rx, delivered, dups, late, trips, other;
static uint64_t lost[3], safe_events[3];     /* by cause: CAUSE_NONE (link OK), CAUSE_QUIET, CAUSE_DRIVER */
static uint32_t seen[4096 / 32];             /* message numbers received, for the last 4096 */
static uint32_t first_sq, last_sq, last_st;
static unsigned tal_ms = 500, secs = 70;
static int started, breaker_open, ended, driver_ok, safe = CAUSE_NONE;
static int outage = CAUSE_NONE;           /* the last outage, and when it ended */
static uint64_t outage_end;
static struct { uint32_t from, to; int cause; } gaps[32];   /* the last gaps, to credit late messages */
static unsigned ngaps;
static char evs[BV_EVENTS][BV_EVLEN];
static unsigned nev;
static struct breaker_view *view;

static const char *cause_name[3] = { "with the link OK", "while both networks were down", "while the driver was away" };

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

#define LOG(...) do { printf("[%9.3f] breaker: ", (double)(now_ms() - t0) / 1000.0); printf(__VA_ARGS__); \
                      putchar('\n'); fflush(stdout); } while (0)

/* A log line that also goes into the status view's list of events (called with mu held). */
static void event(const char *fmt, ...)
{
    char b[112];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    LOG("%s", b);
    for (char *p = b; *p; p++)
        if (*p == '"' || *p == '\\' || (unsigned char)*p < 32)
            *p = '\'';
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    snprintf(evs[nev % BV_EVENTS], BV_EVLEN, "%02d:%02d:%02d %s", tm.tm_hour, tm.tm_min, tm.tm_sec, b);
    nev++;
}

/* Copies the state into shared memory (called with mu held). */
static void publish(uint64_t now, int running)
{
    if (!view)
        return;
    uint32_t s = view->seq;
    __atomic_store_n(&view->seq, s + 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    view->running = (uint32_t)running;
    view->up_ms = now - t0;
    view->delivered = delivered;
    view->dups = dups;
    view->late = late;
    view->trips = trips;
    memcpy(view->lost, lost, sizeof lost);
    memcpy(view->safe_events, safe_events, sizeof safe_events);
    view->last_sq = last_sq;
    view->tal_ms = tal_ms;
    view->started = started;
    view->safe_cause = safe;
    view->breaker_open = breaker_open;
    view->ended = ended;
    view->driver_ok = driver_ok;
    view->nev = nev;
    memcpy(view->ev, evs, sizeof evs);
    __atomic_store_n(&view->seq, s + 2, __ATOMIC_RELEASE);
}

static void final_line(void)
{
    printf("BREAKER DONE delivered=%llu lost=%llu (with the link OK %llu, both networks down %llu, driver away %llu) "
           "dups=%llu late_ignored=%llu first_sq=%u last_sq=%u trips=%llu safe_events=%llu (networks quiet %llu, "
           "driver away %llu) breaker=%s\n",
           (unsigned long long)delivered, (unsigned long long)(lost[0] + lost[1] + lost[2]),
           (unsigned long long)lost[CAUSE_NONE], (unsigned long long)lost[CAUSE_QUIET],
           (unsigned long long)lost[CAUSE_DRIVER], (unsigned long long)dups, (unsigned long long)late,
           first_sq, last_sq, (unsigned long long)trips,
           (unsigned long long)(safe_events[CAUSE_QUIET] + safe_events[CAUSE_DRIVER]),
           (unsigned long long)safe_events[CAUSE_QUIET], (unsigned long long)safe_events[CAUSE_DRIVER],
           breaker_open ? "OPEN" : "CLOSED");
    fflush(stdout);
}

/* Watches the allowed age, publishes the state and ends the run. */
static void *watch_main(void *arg)
{
    (void)arg;
    uint64_t next_log = now_ms() + 1000, next_pub = 0;
    for (;;) {
        struct timespec ts = { 0, 5 * 1000000L };
        nanosleep(&ts, NULL);
        uint64_t now = now_ms();
        pthread_mutex_lock(&mu);
        if (started && safe == CAUSE_NONE && !ended && now - last_rx > tal_ms) {
            safe = CAUSE_QUIET;
            safe_events[safe]++;
            event("SAFE DEFAULT: no message for %u ms (allowed age) on either network; breaker left to local "
                  "protection, ALARM raised", tal_ms);
        }
        if (now >= next_log) {
            LOG("delivered=%llu lost=%llu dups=%llu trips=%llu link=%s breaker=%s", (unsigned long long)delivered,
                (unsigned long long)(lost[0] + lost[1] + lost[2]), (unsigned long long)dups,
                (unsigned long long)trips, safe == CAUSE_NONE ? "OK" : "SAFE", breaker_open ? "OPEN" : "CLOSED");
            next_log += 1000;
        }
        if (now >= next_pub) {
            publish(now, 1);
            next_pub = now + 50;
        }
        if (now - t0 >= (uint64_t)secs * 1000u) {
            publish(now, 0);
            final_line();
            exit(0);
        }
        pthread_mutex_unlock(&mu);
    }
    return NULL;
}

/* One message from TwinPath (called with mu held). */
static void on_message(const struct trip_msg *t)
{
    uint64_t now = now_ms();
    int restored = CAUSE_NONE;          /* the outage this message ends, if any */
    tal_ms = t->tal_ms;
    if (!started) {
        started = 1;
        first_sq = t->sq;
        last_sq = t->sq - 1;
        last_st = t->st;
        breaker_open = t->cmd == TRIP_CMD_TRIP;
        event("first message: sq=%u state=%u, breaker %s", t->sq, t->st, breaker_open ? "OPEN" : "CLOSED");
    } else if (safe != CAUSE_NONE) {
        restored = safe;
        outage = safe;
        outage_end = now;
        safe = CAUSE_NONE;
        if (restored == CAUSE_QUIET)
            event("LINK RESTORED after %llu ms: messages arriving again", (unsigned long long)(now - last_rx));
        else
            event("LINK RESTORED: messages arriving again through the restarted driver");
    }
    last_rx = now;
    if (t->sq == last_sq || (int32_t)(t->sq - last_sq) < 0) {
        unsigned b = t->sq % 4096;
        if (last_sq - t->sq < 4096 && (seen[b / 32] >> (b % 32) & 1)) {
            dups++;                     /* TwinPath must never deliver one twice: counted to show it */
            LOG("DUPLICATE message sq=%u", t->sq);
        } else {
            late++;                     /* arrived after newer ones: too old to act on, but not lost */
            seen[b / 32] |= 1u << (b % 32);
            for (unsigned i = 0; i < 32 && i < ngaps; i++) {
                unsigned g = (ngaps - 1 - i) % 32;
                if ((uint32_t)(t->sq - gaps[g].from) <= (uint32_t)(gaps[g].to - gaps[g].from)) {
                    if (lost[gaps[g].cause])
                        lost[gaps[g].cause]--;
                    break;
                }
            }
            LOG("late message sq=%u (newest %u): ignored, no longer counted as lost", t->sq, last_sq);
        }
        return;
    }
    for (uint32_t s = last_sq + 1; s != t->sq + 1; s++) {   /* mark this one, clear the skipped */
        unsigned b = s % 4096;
        if (s == t->sq)
            seen[b / 32] |= 1u << (b % 32);
        else
            seen[b / 32] &= ~(1u << (b % 32));
    }
    if (t->sq != last_sq + 1) {
        uint32_t k = t->sq - last_sq - 1;
        int c = outage != CAUSE_NONE && now - outage_end <= 1000 ? outage : CAUSE_NONE;
        lost[c] += k;
        gaps[ngaps % 32].from = last_sq + 1;
        gaps[ngaps % 32].to = t->sq - 1;
        gaps[ngaps % 32].cause = c;
        ngaps++;
        event("GAP: %u message(s) never arrived (sq %u..%u) %s", k, last_sq + 1, t->sq - 1, cause_name[c]);
    }
    last_sq = t->sq;
    if (t->type == TRIP_TYPE_END) {
        if (!ended)
            event("relay ended the session (planned): no more messages expected");
        ended = 1;
        return;
    }
    delivered++;
    if (t->st != last_st) {
        last_st = t->st;
        if (t->cmd == TRIP_CMD_TRIP) {
            trips++;
            breaker_open = 1;
            LOG("TRIP received (state %u): breaker OPEN", t->st);
        } else {
            breaker_open = 0;
            LOG("CLOSE received (state %u): breaker CLOSED", t->st);
        }
    }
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
    int sfd = shm_open(BREAKER_VIEW_SHM, O_RDWR | O_CREAT, 0644);
    if (sfd >= 0 && ftruncate(sfd, sizeof *view) == 0) {
        void *p = mmap(NULL, sizeof *view, PROT_READ | PROT_WRITE, MAP_SHARED, sfd, 0);
        view = p == MAP_FAILED ? NULL : p;
    }
    if (view)
        memset(view, 0, sizeof *view);
    else
        LOG("no shared memory for the status view: %s", strerror(errno));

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
    int fd = -1, opened = 0;
    for (;;) {
        if (fd < 0) {                   /* (re)open the device; until the driver answers, retry */
            fd = open(dev, O_RDONLY);
            if (fd < 0) {
                struct timespec ts = { 0, 20 * 1000000L };
                nanosleep(&ts, NULL);
                continue;
            }
            pthread_mutex_lock(&mu);
            driver_ok = 1;
            if (opened++)
                event("TwinPath driver back: %s open again", dev);
            pthread_mutex_unlock(&mu);
        }
        ssize_t n = read(fd, f, sizeof f);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            int e = errno;
            close(fd);
            fd = -1;
            pthread_mutex_lock(&mu);
            driver_ok = 0;
            if (started && !ended) {
                if (safe == CAUSE_NONE)
                    safe_events[CAUSE_DRIVER]++;
                safe = CAUSE_DRIVER;
                event("SAFE DEFAULT: TwinPath driver gone (read: %s); breaker left to local protection, "
                      "ALARM raised", strerror(e));
            } else {
                event("TwinPath driver gone (read: %s)", strerror(e));
            }
            pthread_mutex_unlock(&mu);
            continue;
        }
        pthread_mutex_lock(&mu);
        if (trip_decode(f, (size_t)n, &t))
            on_message(&t);
        else
            other++;
        pthread_mutex_unlock(&mu);
    }
}
