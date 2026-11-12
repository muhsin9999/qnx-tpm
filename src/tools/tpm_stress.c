/*
 * tpm-stress: several processes using the TPM at once through QNX's tabrm
 * (/dev/tpmrm0) and therefore through our driver (/dev/tpm0).
 *
 * Each client process, using the standard TSS 2.0 Enhanced System API:
 *   - creates its own ECC P-256 signing key in the TPM (a transient object
 *     that tabrm must swap in and out between clients),
 *   - loops: GetRandom(32); every 5th round signs a fresh digest and asks
 *     the TPM to verify the signature.
 * Every result is checked. The parent then compares the driver's own
 * counters (devctl on /dev/tpm0) before and after.
 *
 * usage: tpm-stress [-c clients] [-n rounds] [-T tcti-conf]
 */
#include <tss2/tss2_esys.h>
#include <tss2/tss2_tctildr.h>
#include <tss2/tss2_rc.h>

#include "tpm_dcmd.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

typedef struct result {
    int id;
    unsigned ops, fails, signs;
    uint64_t total_us, worst_us, keygen_us;
    TSS2_RC first_err;
} result;

static void record(result *r, uint64_t t0, TSS2_RC rc)
{
    uint64_t dt = now_us() - t0;
    r->ops++;
    r->total_us += dt;
    if (dt > r->worst_us)
        r->worst_us = dt;
    if (rc != TSS2_RC_SUCCESS) {
        r->fails++;
        if (!r->first_err)
            r->first_err = rc;
    }
}

static void client(int id, int rounds, const char *tcti_conf, int out_fd)
{
    result r;
    TSS2_TCTI_CONTEXT *tcti = NULL;
    ESYS_CONTEXT *ectx = NULL;
    ESYS_TR key = ESYS_TR_NONE;
    TSS2_RC rc;
    uint64_t t0;
    int i;

    memset(&r, 0, sizeof r);
    r.id = id;

    rc = Tss2_TctiLdr_Initialize(tcti_conf, &tcti);
    if (rc == TSS2_RC_SUCCESS)
        rc = Esys_Initialize(&ectx, tcti, NULL);
    if (rc != TSS2_RC_SUCCESS) {
        r.fails = 1;
        r.first_err = rc;
        goto out;
    }

    {   /* ECC P-256 ECDSA signing key under the owner hierarchy */
        TPM2B_SENSITIVE_CREATE sens = { 0 };
        TPM2B_PUBLIC pub = { 0 };
        TPM2B_DATA outside = { 0 };
        TPML_PCR_SELECTION pcrs = { 0 };
        pub.publicArea.type = TPM2_ALG_ECC;
        pub.publicArea.nameAlg = TPM2_ALG_SHA256;
        pub.publicArea.objectAttributes = TPMA_OBJECT_USERWITHAUTH | TPMA_OBJECT_SIGN_ENCRYPT |
            TPMA_OBJECT_FIXEDTPM | TPMA_OBJECT_FIXEDPARENT | TPMA_OBJECT_SENSITIVEDATAORIGIN;
        pub.publicArea.parameters.eccDetail.symmetric.algorithm = TPM2_ALG_NULL;
        pub.publicArea.parameters.eccDetail.scheme.scheme = TPM2_ALG_ECDSA;
        pub.publicArea.parameters.eccDetail.scheme.details.ecdsa.hashAlg = TPM2_ALG_SHA256;
        pub.publicArea.parameters.eccDetail.curveID = TPM2_ECC_NIST_P256;
        pub.publicArea.parameters.eccDetail.kdf.scheme = TPM2_ALG_NULL;
        /* make each client's key different */
        pub.publicArea.unique.ecc.x.size = 4;
        memcpy(pub.publicArea.unique.ecc.x.buffer, &id, 4);
        t0 = now_us();
        rc = Esys_CreatePrimary(ectx, ESYS_TR_RH_OWNER, ESYS_TR_PASSWORD, ESYS_TR_NONE, ESYS_TR_NONE,
                                &sens, &pub, &outside, &pcrs, &key, NULL, NULL, NULL, NULL);
        r.keygen_us = now_us() - t0;
        record(&r, t0, rc);
        if (rc != TSS2_RC_SUCCESS)
            goto out;
    }

    for (i = 0; i < rounds; i++) {
        TPM2B_DIGEST *rnd = NULL;
        t0 = now_us();
        rc = Esys_GetRandom(ectx, ESYS_TR_NONE, ESYS_TR_NONE, ESYS_TR_NONE, 32, &rnd);
        if (rc == TSS2_RC_SUCCESS && rnd->size != 32)
            rc = 1;
        record(&r, t0, rc);

        if (rc == TSS2_RC_SUCCESS && i % 5 == 0) {
            TPM2B_DIGEST digest = { .size = 32 };
            TPMT_SIG_SCHEME scheme = { .scheme = TPM2_ALG_ECDSA };
            TPMT_TK_HASHCHECK ticket = { .tag = TPM2_ST_HASHCHECK, .hierarchy = TPM2_RH_NULL };
            TPMT_SIGNATURE *sig = NULL;
            TPMT_TK_VERIFIED *ok = NULL;
            scheme.details.ecdsa.hashAlg = TPM2_ALG_SHA256;
            memcpy(digest.buffer, rnd->buffer, 32);   /* sign the random bytes */
            t0 = now_us();
            rc = Esys_Sign(ectx, key, ESYS_TR_PASSWORD, ESYS_TR_NONE, ESYS_TR_NONE,
                           &digest, &scheme, &ticket, &sig);
            record(&r, t0, rc);
            if (rc == TSS2_RC_SUCCESS) {
                t0 = now_us();
                rc = Esys_VerifySignature(ectx, key, ESYS_TR_NONE, ESYS_TR_NONE, ESYS_TR_NONE,
                                          &digest, sig, &ok);
                record(&r, t0, rc);
                if (rc == TSS2_RC_SUCCESS)
                    r.signs++;
                /* and a tampered digest must be rejected */
                digest.buffer[0] ^= 1;
                t0 = now_us();
                rc = Esys_VerifySignature(ectx, key, ESYS_TR_NONE, ESYS_TR_NONE, ESYS_TR_NONE,
                                          &digest, sig, NULL);
                record(&r, t0, rc == TSS2_RC_SUCCESS ? 1 : TSS2_RC_SUCCESS);
            }
            Esys_Free(sig);
            Esys_Free(ok);
        }
        Esys_Free(rnd);
    }

out:
    if (key != ESYS_TR_NONE)
        Esys_FlushContext(ectx, key);
    if (ectx)
        Esys_Finalize(&ectx);
    if (tcti)
        Tss2_TctiLdr_Finalize(&tcti);
    if (write(out_fd, &r, sizeof r) != (ssize_t)sizeof r)
        _exit(3);
    _exit(r.fails ? 1 : 0);
}

static int driver_info(tpm_drv_info *info)
{
    int fd = open("/dev/tpm0", O_RDONLY);   /* read-only opens are allowed beside tabrm */
    int rc;
    if (fd < 0)
        return -1;
    rc = devctl(fd, DCMD_TPM_GET_INFO, info, sizeof *info, NULL);
    close(fd);
    return rc == EOK ? 0 : -1;
}

int main(int argc, char **argv)
{
    const char *tcti_conf = getenv("TPM2TOOLS_TCTI");
    int clients = 4, rounds = 200, opt, i, p[2], failures = 0, have_info;
    unsigned ops = 0, fails = 0, signs = 0;
    uint64_t t0, wall, worst = 0, total = 0, keygen_worst = 0;
    tpm_drv_info before, after;

    while ((opt = getopt(argc, argv, "c:n:T:")) != -1) {
        if (opt == 'c') clients = atoi(optarg);
        else if (opt == 'n') rounds = atoi(optarg);
        else if (opt == 'T') tcti_conf = optarg;
        else { fprintf(stderr, "usage: %s [-c clients] [-n rounds] [-T tcti]\n", argv[0]); return 2; }
    }
    if (!tcti_conf)
        tcti_conf = "libtcti_tabrm.so.1:/dev/tpmrm0";
    setvbuf(stdout, NULL, _IONBF, 0);

    /* tabrm holds /dev/tpm0 for writing: a second writer must be refused. */
    {
        int fd = open("/dev/tpm0", O_RDWR);
        int busy = fd < 0 && errno == EBUSY;
        if (fd >= 0) close(fd);
        printf("%s  second writer on /dev/tpm0 refused with EBUSY\n", busy ? "PASS" : "FAIL");
        failures += !busy;
    }

    have_info = driver_info(&before) == 0;
    if (pipe(p)) { perror("pipe"); return 1; }
    t0 = now_us();
    for (i = 0; i < clients; i++) {
        pid_t pid = fork();
        if (pid == 0) {
            close(p[0]);
            client(i, rounds, tcti_conf, p[1]);
        }
        if (pid < 0) { perror("fork"); return 1; }
    }
    close(p[1]);
    for (i = 0; i < clients; i++) {
        result r;
        if (read(p[0], &r, sizeof r) != (ssize_t)sizeof r) { failures++; continue; }
        printf("      client %d: %u TPM calls, %u failed, %u signatures verified, key %llu ms, "
               "mean %llu us, worst %llu us%s%s\n",
               r.id, r.ops, r.fails, r.signs, (unsigned long long)(r.keygen_us / 1000),
               (unsigned long long)(r.ops ? r.total_us / r.ops : 0), (unsigned long long)r.worst_us,
               r.first_err ? ", first error: " : "", r.first_err ? Tss2_RC_Decode(r.first_err) : "");
        ops += r.ops; fails += r.fails; signs += r.signs; total += r.total_us;
        if (r.worst_us > worst) worst = r.worst_us;
        if (r.keygen_us > keygen_worst) keygen_worst = r.keygen_us;
    }
    while (wait(NULL) > 0)
        ;
    wall = now_us() - t0;

    printf("%s  %d clients x %d rounds: %u TPM calls, %u failed, %u signatures made and verified, "
           "tampered digests rejected\n", fails ? "FAIL" : "PASS", clients, rounds, ops, fails, signs);
    printf("      wall %.1f s, %.0f calls/s, mean %llu us per call, worst %llu us\n",
           (double)wall / 1e6, ops * 1e6 / (double)wall, (unsigned long long)(ops ? total / ops : 0),
           (unsigned long long)worst);
    failures += fails != 0;

    if (have_info && driver_info(&after) == 0) {
        unsigned long long cmds = after.commands - before.commands;
        unsigned long long errs = after.errors - before.errors;
        printf("%s  driver: %llu commands reached the chip (incl. tabrm's context swaps), "
               "%llu errors, %llu timeouts, %llu retries, slowest %u us\n",
               errs ? "FAIL" : "PASS", cmds, errs,
               (unsigned long long)(after.timeouts - before.timeouts),
               (unsigned long long)(after.retries - before.retries), after.busy_us_max);
        failures += errs != 0;
    }
    printf("%s\n", failures ? "STRESS FAILED" : "STRESS PASSED");
    return failures != 0;
}
