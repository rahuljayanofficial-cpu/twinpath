/*
 * tpsup - keeps one TwinPath driver running: starts it, and starts it again
 * whenever it dies. SIGTERM stops the driver (which then prints its final
 * counters) and the supervisor with it. Each start gets TWINPATH_RESTARTS=<n>
 * in its environment, so the driver can show how often it was started again.
 * If the driver dies within 2 s of starting, the wait before the next start
 * doubles (up to 32 times the base wait), so a driver that cannot start does
 * not spin.
 *
 *   tpsup [-p PIDFILE] [-w MS] -- COMMAND [ARGS...]
 *     -p  write the driver's process id here on every start
 *     -w  wait before starting it again, in ms (default 200)
 *
 * Copyright (c) 2026 the TwinPath authors. MIT licence, see LICENSE.
 */
#include <errno.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/wait.h>

extern char **environ;
static volatile sig_atomic_t stop;

static void on_term(int s)
{
    (void)s;
    stop = 1;
}

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void say(const char *fmt, ...)
{
    struct timespec ts;
    struct tm tm;
    clock_gettime(CLOCK_REALTIME, &ts);
    localtime_r(&ts.tv_sec, &tm);
    printf("[tpsup %02d:%02d:%02d.%03ld] ", tm.tm_hour, tm.tm_min, tm.tm_sec, ts.tv_nsec / 1000000L);
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
    fflush(stdout);
}

static const char *how(int st, char *b, size_t sz)
{
    static const struct { int n; const char *name; } k[] = {
        { SIGKILL, "SIGKILL" }, { SIGTERM, "SIGTERM" }, { SIGSEGV, "SIGSEGV" }, { SIGABRT, "SIGABRT" },
        { SIGBUS, "SIGBUS" }, { SIGILL, "SIGILL" }, { SIGFPE, "SIGFPE" }, { SIGINT, "SIGINT" },
    };
    if (WIFEXITED(st)) {
        snprintf(b, sz, "exited with status %d", WEXITSTATUS(st));
        return b;
    }
    for (size_t i = 0; i < sizeof k / sizeof k[0]; i++)
        if (WIFSIGNALED(st) && WTERMSIG(st) == k[i].n) {
            snprintf(b, sz, "killed by %s", k[i].name);
            return b;
        }
    snprintf(b, sz, "ended (status 0x%x)", st);
    return b;
}

int main(int argc, char **argv)
{
    const char *pidfile = NULL;
    unsigned wait_ms = 200, restarts = 0, quick = 0;
    int c;
    while ((c = getopt(argc, argv, "p:w:")) != -1) {
        switch (c) {
        case 'p': pidfile = optarg; break;
        case 'w': wait_ms = (unsigned)strtoul(optarg, NULL, 0); break;
        default: optind = argc; break;
        }
    }
    if (optind >= argc) {
        fprintf(stderr, "usage: tpsup [-p PIDFILE] [-w MS] -- COMMAND [ARGS...]\n");
        return 2;
    }
    char **cmd = argv + optind;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_term;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    for (;;) {
        char n[16], b[64];
        snprintf(n, sizeof n, "%u", restarts);
        setenv("TWINPATH_RESTARTS", n, 1);
        pid_t pid;
        int e = posix_spawnp(&pid, cmd[0], NULL, NULL, cmd, environ);
        if (e) {
            say("cannot start %s: %s", cmd[0], strerror(e));
            return 1;
        }
        if (pidfile) {
            FILE *f = fopen(pidfile, "w");
            if (f) {
                fprintf(f, "%d\n", (int)pid);
                fclose(f);
            }
        }
        if (restarts)
            say("%s started again, pid %d (restart %u)", cmd[0], (int)pid, restarts);
        else
            say("%s started, pid %d", cmd[0], (int)pid);
        uint64_t born = now_ms();
        int st = 0, told = 0;
        for (;;) {                      /* poll, so a stop request is never missed */
            pid_t w = waitpid(pid, &st, WNOHANG);
            if (w == pid)
                break;
            if (w < 0 && errno != EINTR) {
                say("waitpid: %s", strerror(errno));
                return 1;
            }
            if (stop && !told) {
                kill(pid, SIGTERM);
                told = 1;
            }
            struct timespec ts = { 0, 20 * 1000000L };
            nanosleep(&ts, NULL);
        }
        if (stop) {
            say("%s stopped on request (%s)", cmd[0], how(st, b, sizeof b));
            return 0;
        }
        quick = now_ms() - born < 2000 ? quick + 1 : 0;
        unsigned delay = wait_ms << (quick < 5 ? quick : 5);
        restarts++;
        say("%s pid %d %s: starting it again in %u ms", cmd[0], (int)pid, how(st, b, sizeof b), delay);
        struct timespec ts = { (time_t)(delay / 1000u), (long)(delay % 1000u) * 1000000L };
        while (nanosleep(&ts, &ts) == -1 && errno == EINTR && !stop)
            ;
        if (stop)
            return 0;
    }
}
