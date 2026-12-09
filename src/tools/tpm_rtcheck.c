/*
 * tpm-rtcheck: does TPM work disturb a real-time control loop?
 *
 * A car's controller (brakes, steering, a motor) runs a fixed-rate loop and
 * must never be late. The same ECU may also use the TPM: signing logs,
 * checking an update, unsealing a key. TPM commands are slow and the driver
 * polls the chip while it waits. The question is whether that work, done on
 * behalf of a low-priority app, can delay the loop.
 *
 *   tpm-rtcheck loop [-p PRIO] [-t SECONDS] [-c CPU] [-k]
 *       A 1 kHz loop at SCHED_FIFO PRIO (default 50), pinned to one CPU. It
 *       measures the gap between wake-ups; over 1.5 ms means a missed cycle.
 *       -k (VM only) keeps the virtual CPU awake with a priority-1 thread.
 *   tpm-rtcheck load [-t SECONDS] [-c CPU] [-d DEVICE]
 *       A low-priority app that keeps the TPM busy: TPM2_GetRandom, back to
 *       back, straight to /dev/tpm0. Run it with `on -p 10`.
 *
 * Both pin themselves to one CPU, so they compete for it, as they would on a
 * single-core controller.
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
#include <sys/mman.h>
#include <sys/neutrino.h>

#include "tpm2_cmd.h"

#define PERIOD_NS 1000000LL                 /* 1 kHz */
#define HBINS     2000                      /* lateness histogram, 10 us bins, up to 20 ms */

static int64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000000LL + t.tv_nsec;
}

static void pin(int cpu)
{
    unsigned mask = 1u << cpu;
    if (ThreadCtl(_NTO_TCTL_RUNMASK, (void *)(uintptr_t)mask) == -1) perror("ThreadCtl runmask");
}

static volatile int awake_run = 1;
static void *keep_awake(void *arg)
{
    /* VM only: a busy thread at priority 1, below everything in the test. A
     * virtual CPU that goes idle is parked by the host and can take
     * milliseconds to wake; keeping it busy removes that noise. */
    struct sched_param sp = { .sched_priority = 1 };
    pthread_setschedparam(pthread_self(), SCHED_RR, &sp);
    pin((int)(intptr_t)arg);
    volatile unsigned long n = 0;
    while (awake_run) n++;
    return NULL;
}

/* QNX 8.0's timer ticks every 1 ms, so each wake-up lands on a tick. The loop
 * therefore measures the gap between consecutive wake-ups: ideally 1.000 ms.
 * A gap over 1.5 ms means a tick was missed: the controller skipped a cycle. */
static int run_loop(int prio, int secs, int cpu, int awake)
{
    static uint32_t hist[HBINS + 1];
    pthread_t ka;
    if (awake) pthread_create(&ka, NULL, keep_awake, (void *)(intptr_t)cpu);
    struct sched_param sp = { .sched_priority = prio };
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp)) perror("pthread_setschedparam");
    pin(cpu);
    mlockall(MCL_CURRENT | MCL_FUTURE);

    long n = (long)secs * 1000, missed = 0, gaps = 0, over5 = 0;
    int64_t worst = 0, prev = 0;
    int64_t next = now_ns() + PERIOD_NS;
    volatile double work = 0;
    for (long i = 0; i < n + 1; i++) {
        struct timespec ts = { next / 1000000000LL, next % 1000000000LL };
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {}
        int64_t t = now_ns();
        if (i > 0) {
            int64_t gap = t - prev;
            gaps++;
            if (gap > worst) worst = gap;
            if (gap > PERIOD_NS * 3 / 2) missed++;
            if (gap > 5 * PERIOD_NS) over5++;
            int64_t b = gap / 10000;
            hist[b > HBINS ? HBINS : b]++;
        }
        prev = t;
        for (int k = 0; k < 2000; k++) work += k * 0.5;      /* a little control work */
        next += PERIOD_NS;
        if (next < t) next = t + PERIOD_NS;                  /* fell behind: don't burst */
    }
    awake_run = 0;
    if (awake) pthread_join(ka, NULL);
    long acc = 0, p99 = 0;
    for (int b = 0; b <= HBINS; b++) { acc += hist[b]; if (acc >= gaps - gaps / 100) { p99 = (long)b * 10 + 10; break; } }
    printf("RTLOOP prio=%d cpu=%d gaps=%ld p99_gap_us<=%ld worst_gap_us=%.1f missed_ticks=%ld (gap > 1.5 ms) gaps_over_5ms=%ld\n",
           prio, cpu, gaps, p99, worst / 1000.0, missed, over5);
    return 0;
}

static int run_load(int secs, int cpu, const char *dev)
{
    pin(cpu);
    int fd = open(dev, O_RDWR);
    if (fd == -1) { perror(dev); return 1; }
    uint8_t cmd[64], rsp[256];
    size_t len = cmd_get_random(cmd, 32);
    long ok = 0, bad = 0;
    int64_t end = now_ns() + (int64_t)secs * 1000000000LL;
    while (now_ns() < end) {
        if (write(fd, cmd, len) != (ssize_t)len) { bad++; continue; }
        ssize_t got = read(fd, rsp, sizeof rsp);
        if (got >= 10 && rsp[6] == 0 && rsp[7] == 0 && rsp[8] == 0 && rsp[9] == 0) ok++; else bad++;
    }
    close(fd);
    printf("TPMLOAD commands=%ld failed=%ld per_second=%.0f\n", ok, bad, (double)ok / secs);
    return bad ? 1 : 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: tpm-rtcheck loop [-p prio] [-t secs] [-c cpu] [-k] | load [-t secs] [-c cpu] [-d dev]\n");
        return 2;
    }
    const char *mode = argv[1], *dev = "/dev/tpm0";
    int prio = 50, secs = 20, cpu = 0, awake = 0, opt;
    optind = 2;
    while ((opt = getopt(argc, argv, "p:t:c:d:k")) != -1) {
        switch (opt) {
        case 'p': prio = atoi(optarg); break;
        case 't': secs = atoi(optarg); break;
        case 'c': cpu = atoi(optarg); break;
        case 'd': dev = optarg; break;
        case 'k': awake = 1; break;
        default: return 2;
        }
    }
    if (!strcmp(mode, "loop")) return run_loop(prio, secs, cpu, awake);
    if (!strcmp(mode, "load")) return run_load(secs, cpu, dev);
    fprintf(stderr, "unknown mode %s\n", mode);
    return 2;
}
