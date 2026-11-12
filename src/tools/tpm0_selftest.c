/*
 * tpm0-selftest: exercise /dev/tpm0 directly on QNX (no TSS involved).
 *   - TPM2_Startup (accepts "already started")
 *   - N GetRandom round trips, with timing
 *   - PCR 16: reset, extend with SHA-256 of a file (or a fixed string),
 *     read back, and compare with SHA-256 computed here
 *   - the driver's own counters via devctl
 *
 * usage: tpm0-selftest [-d /dev/tpm0] [-n 1000] [-f file]
 */
#include "tpm2_cmd.h"
#include "sha256.h"
#include "tpm_dcmd.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int fd;
static int failures;

static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static int xfer(const uint8_t *cmd, size_t len, uint8_t *rsp, size_t cap, size_t *rlen)
{
    ssize_t n;
    if (write(fd, cmd, len) != (ssize_t)len) {
        printf("  write: %s\n", strerror(errno));
        return -1;
    }
    n = read(fd, rsp, cap);
    if (n < 10) {
        printf("  read: %s\n", n < 0 ? strerror(errno) : "short response");
        return -1;
    }
    *rlen = (size_t)n;
    return 0;
}

static void result(int ok, const char *what)
{
    printf("%s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static void hex(const char *label, const uint8_t *p)
{
    int i;
    printf("      %s ", label);
    for (i = 0; i < 32; i++) printf("%02x", p[i]);
    printf("\n");
}

static int hash_file(const char *path, uint8_t out[32])
{
    sha256_ctx c;
    uint8_t buf[4096];
    size_t n;
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    sha256_init(&c);
    while ((n = fread(buf, 1, sizeof buf, f)) > 0)
        sha256_update(&c, buf, n);
    fclose(f);
    sha256_final(&c, out);
    return 0;
}

int main(int argc, char **argv)
{
    const char *dev = "/dev/tpm0", *file = NULL;
    uint8_t cmd[256], rsp[4096], m[32], zero[32] = { 0 }, cat[64], expect[32];
    const uint8_t *dig;
    size_t clen, rlen;
    int n = 1000, i, bad = 0, opt;
    uint64_t t0, worst = 0, total = 0;
    tpm_drv_info info;

    while ((opt = getopt(argc, argv, "d:n:f:")) != -1) {
        if (opt == 'd') dev = optarg;
        else if (opt == 'n') n = atoi(optarg);
        else if (opt == 'f') file = optarg;
        else { fprintf(stderr, "usage: %s [-d dev] [-n count] [-f file]\n", argv[0]); return 2; }
    }
    if ((fd = open(dev, O_RDWR)) < 0) {
        printf("FAIL  open %s: %s\n", dev, strerror(errno));
        return 1;
    }

    clen = cmd_startup_clear(cmd);
    result(xfer(cmd, clen, rsp, sizeof rsp, &rlen) == 0 &&
           (rsp_code(rsp) == TPM2_RC_SUCCESS || rsp_code(rsp) == TPM2_RC_INITIALIZE),
           "TPM2_Startup (or already started)");

    clen = cmd_get_random(cmd, 32);
    for (i = 0; i < n; i++) {
        uint64_t dt;
        t0 = now_us();
        if (xfer(cmd, clen, rsp, sizeof rsp, &rlen) || rsp_code(rsp) || get16(rsp + 10) != 32)
            bad++;
        dt = now_us() - t0;
        total += dt;
        if (dt > worst) worst = dt;
    }
    {
        char what[128];
        snprintf(what, sizeof what, "%d x GetRandom(32): %d failed, mean %llu us, worst %llu us",
                 n, bad, (unsigned long long)(n ? total / (uint64_t)n : 0), (unsigned long long)worst);
        result(bad == 0, what);
    }

    clen = cmd_pcr_reset(cmd, 16);
    result(xfer(cmd, clen, rsp, sizeof rsp, &rlen) == 0 && rsp_code(rsp) == 0, "PCR_Reset(16)");
    clen = cmd_pcr_read(cmd, 16);
    dig = xfer(cmd, clen, rsp, sizeof rsp, &rlen) == 0 ? pcr_read_digest(rsp, rlen) : NULL;
    result(dig && !memcmp(dig, zero, 32), "PCR16 reads all zeros after reset");

    if (file) {
        if (hash_file(file, m)) {
            printf("FAIL  cannot read %s\n", file);
            return 1;
        }
    } else {
        static const char s[] = "firmware-update-v2.bin contents";
        sha256(s, sizeof s - 1, m);
    }
    clen = cmd_pcr_extend(cmd, 16, m);
    result(xfer(cmd, clen, rsp, sizeof rsp, &rlen) == 0 && rsp_code(rsp) == 0, "PCR_Extend(16, sha256 of update)");
    memcpy(cat, zero, 32);
    memcpy(cat + 32, m, 32);
    sha256(cat, 64, expect);
    clen = cmd_pcr_read(cmd, 16);
    dig = xfer(cmd, clen, rsp, sizeof rsp, &rlen) == 0 ? pcr_read_digest(rsp, rlen) : NULL;
    result(dig && !memcmp(dig, expect, 32), "PCR16 from the TPM equals SHA-256 computed on QNX");
    if (dig) {
        hex("TPM :", dig);
        hex("QNX :", expect);
    }

    if (devctl(fd, DCMD_TPM_GET_INFO, &info, sizeof info, NULL) == EOK) {
        printf("INFO  vendor %04x device %04x rev %u at %#llx, locality %u\n",
               info.did_vid & 0xFFFF, info.did_vid >> 16, info.rid,
               (unsigned long long)info.phys, info.locality);
        printf("INFO  driver: %llu commands, %llu errors, %llu timeouts, %llu retries, "
               "slowest %u us\n",
               (unsigned long long)info.commands, (unsigned long long)info.errors,
               (unsigned long long)info.timeouts, (unsigned long long)info.retries, info.busy_us_max);
    } else {
        result(0, "devctl DCMD_TPM_GET_INFO");
    }
    close(fd);
    printf("%s\n", failures ? "SELFTEST FAILED" : "SELFTEST PASSED");
    return failures != 0;
}
