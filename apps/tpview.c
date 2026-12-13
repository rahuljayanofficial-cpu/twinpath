/*
 * tpview - the status view: a small web server on the QNX target that shows
 * both networks' health, the network TwinPath named as broken, and the
 * breaker's state. It only reads: /dev/twinpath/<node>.json from each driver
 * (opened fresh for every request, so a restarted driver shows up at once) and
 * the breaker's shared memory (view.h). It never opens a frame device, and it
 * runs at normal priority, below the drivers and the breaker.
 *
 *   tpview [-P PORT] [-w PAGE.html] NODE...
 *     GET /             the page
 *     GET /status.json  {"time", "nodes": {NODE: driver JSON or null}, "breaker": state or null}
 *
 * Copyright (c) 2026 the TwinPath authors. MIT licence, see LICENSE.
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <netinet/in.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/time.h>
#include "view.h"

static const char *page = "status.html";
static char **nodes;
static int nnodes;
static const struct breaker_view *bv;
static char body[32768];

static void add(char *b, size_t sz, size_t *n, const char *fmt, ...)
{
    if (*n + 1 >= sz)
        return;
    va_list ap;
    va_start(ap, fmt);
    int k = vsnprintf(b + *n, sz - *n, fmt, ap);
    va_end(ap);
    if (k > 0)
        *n = *n + (size_t)k < sz ? *n + (size_t)k : sz - 1;
}

static long read_file(const char *p, char *b, size_t sz)
{
    int fd = open(p, O_RDONLY);
    if (fd < 0)
        return -1;
    size_t t = 0;
    ssize_t k;
    while (t + 1 < sz && (k = read(fd, b + t, sz - 1 - t)) > 0)
        t += (size_t)k;
    close(fd);
    b[t] = 0;
    return (long)t;
}

static void breaker_json(size_t *n)
{
    if (!bv) {
        int fd = shm_open(BREAKER_VIEW_SHM, O_RDONLY, 0);
        if (fd >= 0) {
            void *p = mmap(NULL, sizeof *bv, PROT_READ, MAP_SHARED, fd, 0);
            close(fd);
            if (p != MAP_FAILED)
                bv = p;
        }
    }
    struct breaker_view v;
    int ok = 0;
    for (int i = 0; bv && i < 1000 && !ok; i++) {   /* sequence lock: copy until it holds still */
        uint32_t s1 = __atomic_load_n(&bv->seq, __ATOMIC_ACQUIRE);
        if (s1 & 1)
            continue;
        memcpy(&v, bv, sizeof v);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        ok = __atomic_load_n(&bv->seq, __ATOMIC_RELAXED) == s1;
    }
    if (!ok) {
        add(body, sizeof body, n, "null");
        return;
    }
    add(body, sizeof body, n,
        "{\"running\":%u,\"up_s\":%.1f,\"delivered\":%llu,\"dups\":%llu,\"late\":%llu,\"trips\":%llu,"
        "\"lost_ok\":%llu,\"lost_quiet\":%llu,\"lost_driver\":%llu,\"safe_quiet\":%llu,\"safe_driver\":%llu,"
        "\"last_sq\":%u,\"tal_ms\":%u,\"started\":%d,\"safe_cause\":%d,\"breaker_open\":%d,\"ended\":%d,"
        "\"driver_ok\":%d,\"events\":[",
        v.running, (double)v.up_ms / 1000.0, (unsigned long long)v.delivered, (unsigned long long)v.dups,
        (unsigned long long)v.late, (unsigned long long)v.trips, (unsigned long long)v.lost[CAUSE_NONE],
        (unsigned long long)v.lost[CAUSE_QUIET], (unsigned long long)v.lost[CAUSE_DRIVER],
        (unsigned long long)v.safe_events[CAUSE_QUIET], (unsigned long long)v.safe_events[CAUSE_DRIVER],
        v.last_sq, v.tal_ms, v.started, v.safe_cause, v.breaker_open, v.ended, v.driver_ok);
    unsigned first = v.nev > BV_EVENTS ? v.nev - BV_EVENTS : 0;
    for (unsigned i = first; i < v.nev; i++) {
        v.ev[i % BV_EVENTS][BV_EVLEN - 1] = 0;
        add(body, sizeof body, n, "%s\"%s\"", i > first ? "," : "", v.ev[i % BV_EVENTS]);
    }
    add(body, sizeof body, n, "]}");
}

static size_t status_json(void)
{
    size_t n = 0;
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    add(body, sizeof body, &n, "{\"time\":\"%02d:%02d:%02d\",\"nodes\":{", tm.tm_hour, tm.tm_min, tm.tm_sec);
    for (int i = 0; i < nnodes; i++) {
        char p[256], js[4096];
        snprintf(p, sizeof p, "/dev/twinpath/%s.json", nodes[i]);
        long k = read_file(p, js, sizeof js);
        add(body, sizeof body, &n, "%s\"%s\":%s", i ? "," : "", nodes[i], k > 0 ? js : "null");
    }
    add(body, sizeof body, &n, "},\"breaker\":");
    breaker_json(&n);
    add(body, sizeof body, &n, "}\n");
    return n;
}

static void send_all(int s, const char *b, size_t n)
{
    while (n) {
        ssize_t k = send(s, b, n, 0);
        if (k <= 0)
            return;
        b += k;
        n -= (size_t)k;
    }
}

static void serve(int c)
{
    char req[2048], path[256] = "", hdr[256];
    ssize_t k = recv(c, req, sizeof req - 1, 0);
    if (k <= 0)
        return;
    req[k] = 0;
    if (sscanf(req, "GET %255s", path) != 1)
        return;
    const char *code = "200 OK", *type = "application/json";
    long len;
    if (!strcmp(path, "/status.json")) {
        len = (long)status_json();
    } else if (!strcmp(path, "/") || !strcmp(path, "/index.html")) {
        type = "text/html; charset=utf-8";
        len = read_file(page, body, sizeof body);
    } else {
        len = -1;
    }
    if (len < 0) {
        code = "404 Not Found";
        type = "text/plain";
        len = snprintf(body, sizeof body, "not here\n");
    }
    int h = snprintf(hdr, sizeof hdr, "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %ld\r\n"
                     "Cache-Control: no-store\r\nConnection: close\r\n\r\n", code, type, len);
    send_all(c, hdr, (size_t)h);
    send_all(c, body, (size_t)len);
}

int main(int argc, char **argv)
{
    int port = 8080, c;
    while ((c = getopt(argc, argv, "P:w:")) != -1) {
        switch (c) {
        case 'P': port = atoi(optarg); break;
        case 'w': page = optarg; break;
        default: optind = argc + 1; break;
        }
    }
    if (optind >= argc) {
        fprintf(stderr, "usage: tpview [-P PORT] [-w PAGE.html] NODE...\n");
        return 2;
    }
    nodes = argv + optind;
    nnodes = argc - optind;
    signal(SIGPIPE, SIG_IGN);
    int s = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof a) < 0 || listen(s, 8) < 0) {
        perror("tpview");
        return 1;
    }
    printf("tpview: serving %s and /status.json on port %d for %d node(s)\n", page, port, nnodes);
    fflush(stdout);
    for (;;) {
        int k = accept(s, NULL, NULL);
        if (k < 0) {
            if (errno == EINTR)
                continue;
            perror("accept");
            return 1;
        }
        struct timeval tv = { 2, 0 };   /* an idle browser connection must not hold the view up */
        setsockopt(k, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        setsockopt(k, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        serve(k);
        close(k);
    }
}
