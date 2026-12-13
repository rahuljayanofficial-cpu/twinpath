/*
 * twinpath - a PRP (IEC 62439-3) redundancy driver for QNX 8.0.
 *
 * Applications write frames to /dev/twinpath/<name>; each goes out on two
 * independent Ethernet networks (LAN A and LAN B) with one sequence number in
 * a PRP Redundancy Control Trailer. On receipt the first copy is delivered
 * once, through read(), and its twin is dropped. Each LAN's health is judged
 * from the twins that arrive or don't, so a broken network is named while the
 * traffic carries on over the other one. /dev/twinpath/<name>.status gives the
 * counters as text.
 *
 * A resource manager (resmgr_attach, iofunc) that sends and receives raw
 * frames through io-sock's BPF devices.
 *
 * Copyright (c) 2026 the TwinPath authors. MIT licence, see LICENSE.
 */
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <net/bpf.h>
#include "prp.h"

#define MAX_NODES 16
#define QLEN      256

struct lan {
    const char *ifname;
    int         fd;           /* BPF descriptor for receiving */
    int         txfd;         /* a second one for sending, so a blocked read never holds up a write */
    unsigned    blen;
    uint8_t    *buf;
    int         down;
    uint64_t    last_ms;      /* last PRP frame received on this LAN */
    uint32_t    miss_run;     /* first copies on the other LAN since this LAN last delivered anything */
    uint64_t    rx, first, late, dup, stale, resync, wronglan, sup, san, other;
    uint64_t    tx, txerr, down_events;
    uint64_t    reads, raw;           /* BPF reads that returned data, frames they held */
    char        why[96];      /* why this LAN was last named DOWN */
};

struct node {
    int               used;
    uint8_t           mac[6];
    uint64_t          last_ms;
    uint16_t          supseq;
    struct prp_window win;
};

static struct lan  L[2];
static struct node nodes[MAX_NODES];
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static const char *name;
static uint8_t  my_mac[6];
static uint16_t app_type = 0x88B5;     /* the application's EtherType (IEEE local experimental) */
static uint16_t tx_seq, sup_seq;
static uint64_t t0, delivered, qdrop;
static unsigned down_run = 50, down_ms = 200, sup_ms = 1000, silent_ms = 2500;
static int      rx_prio = 40;
static unsigned restarts;              /* from the supervisor (tpsup), via TWINPATH_RESTARTS */
#define NEV 8
static char     evs[NEV][128];         /* the last events, for the status view */
static unsigned nev;
static volatile sig_atomic_t stop;

static struct { uint16_t len; uint8_t d[PRP_MAX_FRAME]; } q[QLEN];
static unsigned qhead, qtail;
static struct { int active; rcvid_t rcvid; size_t max; } waiter;

static iofunc_attr_t dev_attr, st_attr, js_attr;

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void say(const char *fmt, ...)
{
    va_list ap;
    printf("[%9.3f] twinpath/%s: ", (double)(now_ms() - t0) / 1000.0, name);
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
    fflush(stdout);
}

/* A log line that also goes into the status view's list of events (called with mu held). */
static void event(const char *fmt, ...)
{
    char b[112];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    say("%s", b);
    for (char *p = b; *p; p++)                 /* keep it a plain JSON string */
        if (*p == '"' || *p == '\\' || (unsigned char)*p < 32)
            *p = '\'';
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    snprintf(evs[nev % NEV], sizeof evs[0], "%02d:%02d:%02d %s", tm.tm_hour, tm.tm_min, tm.tm_sec, b);
    nev++;
}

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

static const char *mac_str(const uint8_t *m, char *b)
{
    sprintf(b, "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
    return b;
}

/* Frames delivered from LAN x whose twin never came on the other LAN. */
static int64_t missing_on(int y)
{
    const struct lan *o = &L[1 - y];
    return (int64_t)(o->first + o->late) - (int64_t)L[y].dup;
}

static int status_text(char *b, size_t sz)
{
    char m[18];
    int n = snprintf(b, sz, "twinpath %s  t=%.1fs  node %s  delivered=%llu queue_drop=%llu\n",
                     name, (double)(now_ms() - t0) / 1000.0, mac_str(my_mac, m),
                     (unsigned long long)delivered, (unsigned long long)qdrop);
    for (int x = 0; x < 2 && n > 0 && (size_t)n < sz; x++) {
        const struct lan *l = &L[x];
        n += snprintf(b + n, sz - (size_t)n,
                      "LAN %c (%s) %-4s rx=%llu first=%llu late=%llu dup=%llu stale=%llu resync=%llu "
                      "wronglan=%llu sup=%llu san=%llu other=%llu tx=%llu txerr=%llu missing_twins=%lld down_events=%llu "
                      "bpf_reads=%llu bpf_frames=%llu\n",
                      PRP_LAN_NAME(x), l->ifname, l->down ? "DOWN" : "UP",
                      (unsigned long long)l->rx, (unsigned long long)l->first, (unsigned long long)l->late,
                      (unsigned long long)l->dup, (unsigned long long)l->stale, (unsigned long long)l->resync,
                      (unsigned long long)l->wronglan, (unsigned long long)l->sup, (unsigned long long)l->san,
                      (unsigned long long)l->other, (unsigned long long)l->tx,
                      (unsigned long long)l->txerr, (long long)missing_on(x),
                      (unsigned long long)l->down_events, (unsigned long long)l->reads, (unsigned long long)l->raw);
    }
    return n;
}

/* The same counters as JSON, for the status view: /dev/twinpath/<name>.json */
static size_t status_json(char *b, size_t sz)
{
    char m[18];
    size_t n = 0;
    add(b, sz, &n, "{\"node\":\"%s\",\"mac\":\"%s\",\"up_s\":%.1f,\"restarts\":%u,\"delivered\":%llu,"
        "\"queue_drop\":%llu,\"lans\":[", name, mac_str(my_mac, m), (double)(now_ms() - t0) / 1000.0, restarts,
        (unsigned long long)delivered, (unsigned long long)qdrop);
    for (int x = 0; x < 2; x++) {
        const struct lan *l = &L[x];
        add(b, sz, &n, "%s{\"lan\":\"%c\",\"if\":\"%s\",\"down\":%d,\"rx\":%llu,\"first\":%llu,\"late\":%llu,"
            "\"dup\":%llu,\"stale\":%llu,\"sup\":%llu,\"tx\":%llu,\"txerr\":%llu,\"missing\":%lld,"
            "\"down_events\":%llu,\"why\":\"%s\"}", x ? "," : "", PRP_LAN_NAME(x), l->ifname, l->down,
            (unsigned long long)l->rx, (unsigned long long)l->first, (unsigned long long)l->late,
            (unsigned long long)l->dup, (unsigned long long)l->stale, (unsigned long long)l->sup,
            (unsigned long long)l->tx, (unsigned long long)l->txerr, (long long)missing_on(x),
            (unsigned long long)l->down_events, l->why);
    }
    add(b, sz, &n, "],\"events\":[");
    unsigned first = nev > NEV ? nev - NEV : 0;
    for (unsigned i = first; i < nev; i++)
        add(b, sz, &n, "%s\"%s\"", i > first ? "," : "", evs[i % NEV]);
    add(b, sz, &n, "]}\n");
    return n;
}

/* ---- LAN health (called with mu held) ---- */

static void lan_down(int x, const char *why)
{
    L[x].down = 1;
    L[x].down_events++;
    snprintf(L[x].why, sizeof L[x].why, "%s", why);
    event("LAN %c (%s) DOWN: %s", PRP_LAN_NAME(x), L[x].ifname, why);
}

static void lan_heard(int x, uint64_t now)
{
    L[x].last_ms = now;
    L[x].miss_run = 0;
    if (L[x].down) {
        L[x].down = 0;
        event("LAN %c (%s) UP: PRP frames arriving again", PRP_LAN_NAME(x), L[x].ifname);
    }
}

static void twin_expected(int y, uint64_t now)
{
    /* Both rules, so a burst of queued frames on one LAN is not taken for a cut. */
    if (++L[y].miss_run >= down_run && !L[y].down && now - L[y].last_ms >= down_ms) {
        char why[96];
        snprintf(why, sizeof why, "%u frames in a row arrived only on LAN %c, none here for %llu ms",
                 L[y].miss_run, PRP_LAN_NAME(1 - y), (unsigned long long)(now - L[y].last_ms));
        lan_down(y, why);
    }
}

/* ---- delivery to the reading application (called with mu held) ---- */

static void deliver(const uint8_t *f, size_t len)
{
    delivered++;
    if (waiter.active) {
        size_t n = len < waiter.max ? len : waiter.max;
        MsgReply(waiter.rcvid, (long)n, f, n);
        waiter.active = 0;
        return;
    }
    if (qtail - qhead >= QLEN) {        /* nobody is reading: keep the newest frames */
        qhead++;
        qdrop++;
    }
    q[qtail % QLEN].len = (uint16_t)len;
    memcpy(q[qtail % QLEN].d, f, len);
    qtail++;
}

static struct node *node_get(const uint8_t *mac)
{
    struct node *spare = NULL, *oldest = &nodes[0];
    for (int i = 0; i < MAX_NODES; i++) {
        if (nodes[i].used && memcmp(nodes[i].mac, mac, 6) == 0)
            return &nodes[i];
        if (!nodes[i].used && !spare)
            spare = &nodes[i];
        if (nodes[i].last_ms < oldest->last_ms)
            oldest = &nodes[i];
    }
    struct node *n = spare ? spare : oldest;
    char m[18];
    memset(n, 0, sizeof *n);
    n->used = 1;
    memcpy(n->mac, mac, 6);
    say("PRP node %s joined", mac_str(mac, m));
    return n;
}

static void handle_frame(int x, const uint8_t *f, size_t len)
{
    if (len < PRP_ETH_HLEN || len > PRP_MAX_FRAME || memcmp(f + 6, my_mac, 6) == 0)
        return;
    uint16_t type = (uint16_t)(f[12] << 8 | f[13]);
    uint16_t seq;
    int lanid;
    size_t inner;
    uint64_t now = now_ms();
    struct lan *l = &L[x];

    pthread_mutex_lock(&mu);
    if (!prp_parse_rct(f, len, &seq, &lanid, &inner)) {
        if (type == app_type) {         /* from a singly attached node: passed up as it is */
            l->san++;
            deliver(f, len);
        } else {
            l->other++;
        }
        pthread_mutex_unlock(&mu);
        return;
    }
    l->rx++;
    lan_heard(x, now);
    if (lanid != (int)PRP_LANID(x))
        l->wronglan++;                  /* LAN A's frame on LAN B or the reverse: miswired */
    struct node *n = node_get(f + 6);
    if (n->last_ms && prp_window_forget(&n->win, seq, now - n->last_ms)) {   /* EntryForgetTime */
        char m[18];
        say("node %s silent %llu ms, back with new numbers: its window is forgotten", mac_str(f + 6, m),
            (unsigned long long)(now - n->last_ms));
    }
    n->last_ms = now;

    if (type == PRP_SUP_ETHERTYPE) {
        uint8_t mac[6];
        uint16_t ss;
        if (prp_parse_supervision(f, inner, mac, &ss)) {
            l->sup++;
            n->supseq = ss;
        }
    } else if (type != app_type) {
        l->other++;
    } else {
        enum prp_verdict v = prp_window_check(&n->win, seq, x);
        switch (v) {
        case PRP_FIRST:
            l->first++;
            twin_expected(1 - x, now);
            deliver(f, inner);
            break;
        case PRP_FIRST_LATE:
            l->late++;
            twin_expected(1 - x, now);
            deliver(f, inner);
            break;
        case PRP_FIRST_RESYNC:
            l->resync++;
            say("sender restarted its sequence (seq %u on LAN %c): new window", seq, PRP_LAN_NAME(x));
            deliver(f, inner);
            break;
        case PRP_DUPLICATE:
            l->dup++;
            break;
        case PRP_STALE:
            l->stale++;
            break;
        }
    }
    pthread_mutex_unlock(&mu);
}

/* ---- sending (called with mu held) ---- */

static int send_both(const uint8_t *frame, size_t len)
{
    uint8_t f[PRP_MAX_FRAME + PRP_ETH_MIN + PRP_RCT_LEN];
    uint16_t seq = tx_seq++;
    int ok = 0;
    for (int x = 0; x < 2; x++) {
        memcpy(f, frame, len);
        size_t n = prp_add_rct(f, len, seq, x);
        if (write(L[x].txfd, f, n) == (ssize_t)n) {
            L[x].tx++;
            ok++;
        } else {
            L[x].txerr++;
        }
    }
    return ok;
}

static void send_supervision(void)
{
    uint8_t f[PRP_ETH_MIN];
    size_t n = prp_build_supervision(f, my_mac, sup_seq++);
    send_both(f, n);
}

/* ---- threads ---- */

static void *rx_main(void *arg)
{
    int x = (int)(intptr_t)arg;
    struct lan *l = &L[x];
    for (;;) {
        ssize_t n = read(l->fd, l->buf, l->blen);
        if (n < 0) {
            if (errno != EINTR) {
                say("LAN %c (%s): read: %s", PRP_LAN_NAME(x), l->ifname, strerror(errno));
                sleep(1);
            }
            continue;
        }
        l->reads++;
        for (uint8_t *p = l->buf; p < l->buf + n;) {
            const struct bpf_hdr *h = (const struct bpf_hdr *)p;
            l->raw++;
            handle_frame(x, p + h->bh_hdrlen, h->bh_caplen);
            p += BPF_WORDALIGN(h->bh_hdrlen + h->bh_caplen);
        }
    }
    return NULL;
}

static void *house_main(void *arg)
{
    (void)arg;
    uint64_t next_sup = 0, next_log = now_ms() + 1000;
    char txt[1024];
    for (;;) {
        struct timespec ts = { 0, 100 * 1000000L };
        nanosleep(&ts, NULL);
        uint64_t now = now_ms();
        pthread_mutex_lock(&mu);
        if (stop) {
            status_text(txt, sizeof txt);
            say("FINAL\n%s", txt);
            exit(0);
        }
        for (int x = 0; x < 2; x++) {
            uint64_t since = L[x].last_ms ? L[x].last_ms : t0;
            if (!L[x].down && now - since > silent_ms) {
                char why[64];
                snprintf(why, sizeof why, "no PRP frame for %u ms", silent_ms);
                lan_down(x, why);
            }
        }
        if (now >= next_sup) {
            send_supervision();
            next_sup = now + sup_ms;
        }
        if (now >= next_log) {
            status_text(txt, sizeof txt);
            say("status\n%s", txt);
            next_log += 1000;
        }
        pthread_mutex_unlock(&mu);
    }
    return NULL;
}

static int start_thread(void *(*fn)(void *), void *arg, int prio)
{
    pthread_attr_t a;
    struct sched_param sp = { .sched_priority = prio };
    pthread_t t;
    pthread_attr_init(&a);
    if (prio > 0) {
        pthread_attr_setinheritsched(&a, PTHREAD_EXPLICIT_SCHED);
        pthread_attr_setschedpolicy(&a, SCHED_FIFO);
        pthread_attr_setschedparam(&a, &sp);
    }
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    return pthread_create(&t, &a, fn, arg);
}

/* ---- network setup ---- */

static int if_up(const char *ifn)
{
    struct ifreq ifr;
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0)
        return -1;
    memset(&ifr, 0, sizeof ifr);
    strlcpy(ifr.ifr_name, ifn, sizeof ifr.ifr_name);
    int rc = ioctl(s, SIOCGIFFLAGS, &ifr);
    if (rc == 0 && !(ifr.ifr_flags & IFF_UP)) {
        ifr.ifr_flags |= IFF_UP;
        rc = ioctl(s, SIOCSIFFLAGS, &ifr);
    }
    close(s);
    return rc;
}

static int if_mac(const char *ifn, uint8_t mac[6])
{
    struct ifaddrs *all, *p;
    int rc = -1;
    if (getifaddrs(&all) != 0)
        return -1;
    for (p = all; p; p = p->ifa_next) {
        if (p->ifa_addr && p->ifa_addr->sa_family == AF_LINK && strcmp(p->ifa_name, ifn) == 0) {
            const struct sockaddr_dl *sdl = (const struct sockaddr_dl *)(const void *)p->ifa_addr;
            if (sdl->sdl_alen == 6) {
                memcpy(mac, LLADDR(sdl), 6);
                rc = 0;
                break;
            }
        }
    }
    freeifaddrs(all);
    return rc;
}

static int bpf_fd(const char *ifn)
{
    struct ifreq ifr;
    unsigned v = 1u << 16;
    int fd = open("/dev/bpf", O_RDWR);
    for (int i = 0; fd < 0 && i < 16; i++) {
        char p[16];
        snprintf(p, sizeof p, "/dev/bpf%d", i);
        fd = open(p, O_RDWR);
    }
    if (fd < 0)
        return -1;
    ioctl(fd, BIOCSBLEN, &v);
    memset(&ifr, 0, sizeof ifr);
    strlcpy(ifr.ifr_name, ifn, sizeof ifr.ifr_name);
    v = 1;
    if (ioctl(fd, BIOCSETIF, &ifr) < 0 || ioctl(fd, BIOCSHDRCMPLT, &v) < 0) {   /* we write the source MAC */
        close(fd);
        return -1;
    }
    return fd;
}

static int bpf_open(struct lan *l)
{
    unsigned v;
    int fd = bpf_fd(l->ifname);
    l->txfd = bpf_fd(l->ifname);
    if (fd < 0 || l->txfd < 0)
        goto fail;
    v = 1;
    if (ioctl(fd, BIOCIMMEDIATE, &v) < 0)
        goto fail;
    /* Capture only PRP supervision frames and the application's EtherType.
     * (io-sock's BPF delivered nothing to a descriptor without a filter program.) */
    struct bpf_insn insns[] = {
        BPF_STMT(BPF_LD + BPF_H + BPF_ABS, 12),
        BPF_JUMP(BPF_JMP + BPF_JEQ + BPF_K, PRP_SUP_ETHERTYPE, 1, 0),
        BPF_JUMP(BPF_JMP + BPF_JEQ + BPF_K, app_type, 0, 1),
        BPF_STMT(BPF_RET + BPF_K, PRP_MAX_FRAME),
        BPF_STMT(BPF_RET + BPF_K, 0),
    };
    struct bpf_program prog = { sizeof insns / sizeof insns[0], insns };
    if (ioctl(fd, BIOCSETF, &prog) < 0)
        goto fail;
    struct timeval tv = { 0, 100000 };          /* a read returns at least every 100 ms */
    if (ioctl(fd, BIOCSRTIMEOUT, &tv) < 0)
        say("LAN %s: BIOCSRTIMEOUT: %s", l->ifname, strerror(errno));
    if (ioctl(fd, BIOCPROMISC, NULL) < 0)       /* PRP needs the same MAC on both LANs */
        say("LAN %s: promiscuous mode refused: %s", l->ifname, strerror(errno));
    if (ioctl(fd, BIOCGBLEN, &l->blen) < 0)
        goto fail;
    if (!(l->buf = malloc(l->blen)))
        goto fail;
    l->fd = fd;
    return 0;
fail:
    say("LAN %s: BPF setup failed: %s", l->ifname, strerror(errno));
    if (fd >= 0)
        close(fd);
    return -1;
}

/* ---- resource manager ---- */

static int io_read(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb)
{
    int st = iofunc_read_verify(ctp, msg, ocb, NULL);
    if (st != EOK)
        return st;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
        return ENOSYS;

    if (ocb->attr == &st_attr || ocb->attr == &js_attr) {   /* the counters, as text or JSON */
        char txt[3072];
        pthread_mutex_lock(&mu);
        int len = ocb->attr == &st_attr ? status_text(txt, sizeof txt) : (int)status_json(txt, sizeof txt);
        pthread_mutex_unlock(&mu);
        if (len < 0)
            len = 0;
        if (len >= (int)sizeof txt)
            len = (int)sizeof txt - 1;
        size_t n = 0;
        if (ocb->offset < len) {
            n = (size_t)(len - ocb->offset);
            if (n > msg->i.nbytes)
                n = msg->i.nbytes;
        }
        MsgReply(ctp->rcvid, (long)n, txt + (n ? ocb->offset : 0), n);
        ocb->offset += (off_t)n;
        return _RESMGR_NOREPLY;
    }

    pthread_mutex_lock(&mu);
    if (qtail != qhead) {               /* a frame is waiting */
        size_t n = q[qhead % QLEN].len;
        if (n > msg->i.nbytes)
            n = msg->i.nbytes;
        MsgReply(ctp->rcvid, (long)n, q[qhead % QLEN].d, n);
        qhead++;
        pthread_mutex_unlock(&mu);
        return _RESMGR_NOREPLY;
    }
    if (ocb->ioflag & O_NONBLOCK) {
        pthread_mutex_unlock(&mu);
        return EAGAIN;
    }
    if (waiter.active) {                /* one blocked reader at a time */
        pthread_mutex_unlock(&mu);
        return EBUSY;
    }
    waiter.active = 1;                  /* reply when the next first copy arrives */
    waiter.rcvid = ctp->rcvid;
    waiter.max = msg->i.nbytes;
    pthread_mutex_unlock(&mu);
    return _RESMGR_NOREPLY;
}

/* A write is one frame: destination MAC (6), EtherType (2), payload. */
static int io_write(resmgr_context_t *ctp, io_write_t *msg, RESMGR_OCB_T *ocb)
{
    uint8_t in[PRP_MAX_FRAME], f[PRP_MAX_FRAME];
    int st = iofunc_write_verify(ctp, msg, ocb, NULL);
    if (st != EOK)
        return st;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
        return ENOSYS;
    if (ocb->attr != &dev_attr)
        return EBADF;
    size_t n = msg->i.nbytes;
    if (n < 8 || n > 1500 + 8)
        return EINVAL;
    if (resmgr_msgget(ctp, in, n, sizeof msg->i) != (ssize_t)n)
        return EFAULT;
    memcpy(f, in, 6);                   /* destination */
    memcpy(f + 6, my_mac, 6);           /* source: this node, the same on both LANs */
    memcpy(f + 12, in + 6, n - 6);      /* EtherType and payload */
    pthread_mutex_lock(&mu);
    int ok = send_both(f, n + 6);
    pthread_mutex_unlock(&mu);
    if (!ok)
        return EIO;                     /* neither LAN took it */
    _IO_SET_WRITE_NBYTES(ctp, n);
    return EOK;
}

static int io_unblock(resmgr_context_t *ctp, io_pulse_t *msg, RESMGR_OCB_T *ocb)
{
    (void)ocb;
    pthread_mutex_lock(&mu);
    if (waiter.active && (waiter.rcvid == ctp->rcvid || waiter.rcvid == (rcvid_t)(intptr_t)msg->value.sival_ptr)) {
        MsgError(waiter.rcvid, EINTR);
        waiter.active = 0;
    }
    pthread_mutex_unlock(&mu);
    return _RESMGR_NOREPLY;
}

static void on_signal(int sig)
{
    (void)sig;
    stop = 1;
}

static void usage(void)
{
    fprintf(stderr,
            "usage: twinpath -n NAME -a IF_A -b IF_B [-e ETHERTYPE] [-m MAC] [-r RUN] [-d MS] [-s SUP_MS] [-q SILENT_MS] [-p PRIO]\n"
            "  -n  name: serves /dev/twinpath/NAME, NAME.status (text) and NAME.json\n"
            "  -a  interface on LAN A, -b interface on LAN B (both carry this node's MAC)\n"
            "  -e  EtherType delivered to readers (default 0x88B5)\n"
            "  -m  node MAC (default: LAN A's)\n"
            "  -r  first copies seen only on one LAN before the other is named DOWN (default 50)\n"
            "  -d  ...and how long that LAN must have been silent, in ms (default 200)\n"
            "  -s  supervision frame period in ms (default 1000)\n"
            "  -q  silence in ms before a LAN is named DOWN (default 2500)\n"
            "  -p  receive thread priority (default 40)\n");
    exit(2);
}

int main(int argc, char **argv)
{
    const char *mac_opt = NULL;
    char m[18], path[PATH_MAX], spath[PATH_MAX], jpath[PATH_MAX];
    int c;

    while ((c = getopt(argc, argv, "n:a:b:e:m:r:d:s:q:p:")) != -1) {
        switch (c) {
        case 'n': name = optarg; break;
        case 'a': L[PRP_LAN_A].ifname = optarg; break;
        case 'b': L[PRP_LAN_B].ifname = optarg; break;
        case 'e': app_type = (uint16_t)strtoul(optarg, NULL, 0); break;
        case 'm': mac_opt = optarg; break;
        case 'r': down_run = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'd': down_ms = (unsigned)strtoul(optarg, NULL, 0); break;
        case 's': sup_ms = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'q': silent_ms = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'p': rx_prio = atoi(optarg); break;
        default: usage();
        }
    }
    if (!name || !L[0].ifname || !L[1].ifname)
        usage();
    t0 = now_ms();
    for (int x = 0; x < 2; x++) {
        if (if_up(L[x].ifname) != 0)
            say("LAN %c: cannot bring %s up: %s", PRP_LAN_NAME(x), L[x].ifname, strerror(errno));
        if (bpf_open(&L[x]) != 0)
            return 1;
    }
    if (mac_opt) {
        unsigned b[6];
        if (sscanf(mac_opt, "%x:%x:%x:%x:%x:%x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6)
            usage();
        for (int i = 0; i < 6; i++)
            my_mac[i] = (uint8_t)b[i];
    } else if (if_mac(L[PRP_LAN_A].ifname, my_mac) != 0) {
        say("cannot read the MAC of %s", L[PRP_LAN_A].ifname);
        return 1;
    }
    const char *rs = getenv("TWINPATH_RESTARTS");
    restarts = rs ? (unsigned)strtoul(rs, NULL, 10) : 0;
    /* NodeRebootInterval: stay silent a moment, so receivers forget the sequence numbers of
       an earlier life of this node, and start the counter somewhere new as well. */
    if (restarts)
        event("started again by its supervisor (restart %u); silent %u ms before sending (NodeRebootInterval)",
              restarts, PRP_NODE_REBOOT_MS);
    usleep(PRP_NODE_REBOOT_MS * 1000u);
    tx_seq = (uint16_t)(ClockCycles() ^ (uint64_t)getpid() * 2654435761u);

    dispatch_t *dpp = dispatch_create();
    if (!dpp) {
        say("dispatch_create: %s", strerror(errno));
        return 1;
    }
    resmgr_attr_t rattr;
    resmgr_connect_funcs_t cfuncs;
    resmgr_io_funcs_t iofuncs;
    memset(&rattr, 0, sizeof rattr);
    rattr.nparts_max = 1;
    rattr.msg_max_size = 2048;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &cfuncs, _RESMGR_IO_NFUNCS, &iofuncs);
    iofuncs.read = io_read;
    iofuncs.write = io_write;
    iofuncs.unblock = io_unblock;
    iofunc_attr_init(&dev_attr, S_IFCHR | 0666, NULL, NULL);
    iofunc_attr_init(&st_attr, S_IFREG | 0444, NULL, NULL);
    iofunc_attr_init(&js_attr, S_IFREG | 0444, NULL, NULL);
    snprintf(path, sizeof path, "/dev/twinpath/%s", name);
    snprintf(spath, sizeof spath, "/dev/twinpath/%s.status", name);
    snprintf(jpath, sizeof jpath, "/dev/twinpath/%s.json", name);
    if (resmgr_attach(dpp, &rattr, path, _FTYPE_ANY, 0, &cfuncs, &iofuncs, &dev_attr) == -1 ||
        resmgr_attach(dpp, &rattr, spath, _FTYPE_ANY, 0, &cfuncs, &iofuncs, &st_attr) == -1 ||
        resmgr_attach(dpp, &rattr, jpath, _FTYPE_ANY, 0, &cfuncs, &iofuncs, &js_attr) == -1) {
        say("resmgr_attach: %s", strerror(errno));
        return 1;
    }
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    say("serving %s: LAN A=%s LAN B=%s, node %s, EtherType 0x%04X", path, L[0].ifname, L[1].ifname,
        mac_str(my_mac, m), app_type);
    pthread_mutex_lock(&mu);
    send_supervision();                 /* announce this node before any data */
    pthread_mutex_unlock(&mu);
    if (start_thread(rx_main, (void *)(intptr_t)PRP_LAN_A, rx_prio) ||
        start_thread(rx_main, (void *)(intptr_t)PRP_LAN_B, rx_prio) ||
        start_thread(house_main, NULL, rx_prio > 5 ? rx_prio - 5 : 0)) {
        say("cannot start threads");
        return 1;
    }
    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    for (;;) {
        if (!dispatch_block(ctp)) {
            if (errno == EINTR)
                continue;
            say("dispatch_block: %s", strerror(errno));
            return 1;
        }
        dispatch_handler(ctp);
    }
}
