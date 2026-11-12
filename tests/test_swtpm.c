/*
 * End-to-end on the host: TIS core -> pretend chip registers -> a real
 * software TPM (swtpm). Proves the bytes we push through the FIFO are
 * commands a real TPM 2.0 understands, and checks a PCR extend against
 * SHA-256 computed independently here.
 *
 * Usage: test_swtpm <swtpm server port>   (see tools/swtpm-host.sh)
 */
#include "tis.h"
#include "sim/tis_sim.h"
#include "sim/swtpm_link.h"
#include "tpm2_cmd.h"
#include "sha256.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { failures++; \
    printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static tis_dev d;
static tis_sim s;

static int run(const uint8_t *cmd, size_t len, uint8_t *rsp, size_t cap, size_t *rlen)
{
    int rc = tis_transact(&d, cmd, len, rsp, cap, rlen);
    if (rc)
        printf("  transact: %s\n", tis_strerror(rc));
    return rc;
}

static void hex(const char *label, const uint8_t *p, size_t n)
{
    size_t i;
    printf("  %s ", label);
    for (i = 0; i < n; i++) printf("%02x", p[i]);
    printf("\n");
}

int main(int argc, char **argv)
{
    swtpm_link link;
    uint8_t cmd[256], rsp[4096], seen[256] = { 0 }, expect[32], cat[64], pcr0[32];
    const uint8_t *dig;
    size_t clen, rlen;
    uint32_t rc;
    int i, distinct = 0, bad = 0;

    if (argc < 2 || swtpm_connect(&link, atoi(argv[1]))) {
        printf("test_swtpm: cannot reach swtpm (start it with tools/swtpm-host.sh)\n");
        return 2;
    }
    sim_init(&s, swtpm_exec, &link);
    CHECK(tis_init(&d, &sim_ops, &s, 0) == TIS_OK, "init");

    /* No firmware has started this TPM; we do it, as the QNX bring-up will. */
    clen = cmd_startup_clear(cmd);
    CHECK(run(cmd, clen, rsp, sizeof rsp, &rlen) == 0, "startup sent");
    rc = rsp_code(rsp);
    CHECK(rc == TPM2_RC_SUCCESS || rc == TPM2_RC_INITIALIZE, "TPM2_Startup rc %#x", rc);

    /* 1000 GetRandom calls with changing burst sizes. */
    for (i = 0; i < 1000; i++) {
        s.burst = 1 + (unsigned)(i % 64);
        clen = cmd_get_random(cmd, 32);
        if (run(cmd, clen, rsp, sizeof rsp, &rlen) || rsp_code(rsp) || get16(rsp + 10) != 32) {
            bad++;
            continue;
        }
        if (!seen[rsp[12]]++) distinct++;
    }
    CHECK(bad == 0, "1000 GetRandom, %d bad", bad);
    CHECK(distinct > 150, "random bytes look random (%d distinct first bytes)", distinct);

    /* PCR 16 is the resettable debug PCR: reset, read zeros, extend, check. */
    clen = cmd_pcr_reset(cmd, 16);
    CHECK(run(cmd, clen, rsp, sizeof rsp, &rlen) == 0 && rsp_code(rsp) == 0, "PCR_Reset rc %#x", rsp_code(rsp));
    clen = cmd_pcr_read(cmd, 16);
    CHECK(run(cmd, clen, rsp, sizeof rsp, &rlen) == 0 && rsp_code(rsp) == 0, "PCR_Read");
    dig = pcr_read_digest(rsp, rlen);
    memset(pcr0, 0, 32);
    CHECK(dig && !memcmp(dig, pcr0, 32), "PCR16 starts at zero");

    {
        static const char update[] = "firmware-update-v2.bin contents";
        uint8_t m[32];
        sha256(update, sizeof update - 1, m);
        clen = cmd_pcr_extend(cmd, 16, m);
        CHECK(run(cmd, clen, rsp, sizeof rsp, &rlen) == 0 && rsp_code(rsp) == 0, "PCR_Extend rc %#x", rsp_code(rsp));
        /* new PCR = SHA256(old PCR || measurement), computed here independently */
        memcpy(cat, pcr0, 32);
        memcpy(cat + 32, m, 32);
        sha256(cat, 64, expect);
    }
    clen = cmd_pcr_read(cmd, 16);
    CHECK(run(cmd, clen, rsp, sizeof rsp, &rlen) == 0, "PCR_Read after extend");
    dig = pcr_read_digest(rsp, rlen);
    CHECK(dig && !memcmp(dig, expect, 32), "TPM PCR16 equals SHA-256 computed on the host");
    if (dig) { hex("tpm  PCR16:", dig, 32); hex("host PCR16:", expect, 32); }

    printf("test_swtpm: %d checks, %d failed (%llu commands, %llu retries)\n", checks, failures,
           (unsigned long long)d.stats.commands, (unsigned long long)d.stats.retries);
    swtpm_close(&link);
    return failures != 0;
}
