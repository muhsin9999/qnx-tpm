/*
 * tpm-heartbeat: an application that keeps using the TPM (GetRandom(32) every
 * few milliseconds, through QNX's tabrm and the TSS ESAPI) and reports how
 * the service behaved: calls, failures, and the longest gap between two
 * successful calls. Used to measure what a driver crash costs while SLM
 * restarts it.
 *
 * On a failed call it does what a careful application does: drops its TSS
 * context and connects again. With -k it instead creates an ECC signing
 * key in the TPM at the start, signs with that same key on every call,
 * and keeps its session on failures: this shows whether an application's
 * keys survive a driver crash.
 *
 * usage: tpm-heartbeat [-k] [-t seconds] [-i interval_ms] [-T tcti-conf]
 */
#include <tss2/tss2_esys.h>
#include <tss2/tss2_tctildr.h>
#include <tss2/tss2_rc.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static TSS2_TCTI_CONTEXT *tcti;
static ESYS_CONTEXT *ectx;

static ESYS_TR key = ESYS_TR_NONE;
static uint8_t *key_blob;      /* the key's ESYS_TR, serialised, to restore it */
static size_t key_blob_len;

/* After a call that failed half-way (for example the driver died between
 * sending and receiving), the ESAPI context is left mid-command and refuses
 * new calls. Start a fresh ESAPI context on the SAME tabrm connection, so
 * the key we loaded is still ours, and restore our handle to that key. */
static TSS2_RC reset_esys(void)
{
    TSS2_RC rc;
    Esys_Finalize(&ectx);      /* does not close a TCTI we passed in */
    rc = Esys_Initialize(&ectx, tcti, NULL);
    if (rc == TSS2_RC_SUCCESS)
        rc = Esys_TR_Deserialize(ectx, key_blob, key_blob_len, &key);
    return rc;
}

static TPM2B_ECC_PARAMETER key_x;   /* public key, to prove a re-created key is the same */
static unsigned keys_recreated;

static TSS2_RC make_key(void)
{
    TPM2B_PUBLIC *out = NULL;
    TSS2_RC rc;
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
    rc = Esys_CreatePrimary(ectx, ESYS_TR_RH_OWNER, ESYS_TR_PASSWORD, ESYS_TR_NONE, ESYS_TR_NONE,
                            &sens, &pub, &outside, &pcrs, &key, &out, NULL, NULL, NULL);
    if (rc == TSS2_RC_SUCCESS) {
        const TPM2B_ECC_PARAMETER *x = &out->publicArea.unique.ecc.x;
        if (key_x.size && (x->size != key_x.size || memcmp(x->buffer, key_x.buffer, x->size)))
            rc = 1;    /* a different key would be a real failure */
        key_x = *x;
    }
    Esys_Free(out);
    return rc;
}

/* Sign a digest with the key made at start, and have the TPM verify it. */
static TSS2_RC sign_once(const TPM2B_DIGEST *d)
{
    TPMT_SIG_SCHEME scheme = { .scheme = TPM2_ALG_ECDSA };
    TPMT_TK_HASHCHECK ticket = { .tag = TPM2_ST_HASHCHECK, .hierarchy = TPM2_RH_NULL };
    TPMT_SIGNATURE *sig = NULL;
    TPMT_TK_VERIFIED *ok = NULL;
    TSS2_RC rc;
    scheme.details.ecdsa.hashAlg = TPM2_ALG_SHA256;
    rc = Esys_Sign(ectx, key, ESYS_TR_PASSWORD, ESYS_TR_NONE, ESYS_TR_NONE, d, &scheme, &ticket, &sig);
    if (rc == TSS2_RC_SUCCESS)
        rc = Esys_VerifySignature(ectx, key, ESYS_TR_NONE, ESYS_TR_NONE, ESYS_TR_NONE, d, sig, &ok);
    Esys_Free(sig);
    Esys_Free(ok);
    return rc;
}

static void disconnect(void)
{
    if (ectx) Esys_Finalize(&ectx);
    if (tcti) Tss2_TctiLdr_Finalize(&tcti);
    ectx = NULL;
    tcti = NULL;
}

static TSS2_RC connect_tpm(const char *conf)
{
    TSS2_RC rc = Tss2_TctiLdr_Initialize(conf, &tcti);
    if (rc == TSS2_RC_SUCCESS)
        rc = Esys_Initialize(&ectx, tcti, NULL);
    if (rc != TSS2_RC_SUCCESS)
        disconnect();
    return rc;
}

int main(int argc, char **argv)
{
    const char *conf = getenv("TPM2TOOLS_TCTI");
    int seconds = 8, interval_ms = 20, opt, printed = 0, keep_key = 0;
    unsigned calls = 0, ok = 0, failed = 0, ok_after_failure = 0;
    uint64_t start, end, last_ok = 0, gap, worst_gap = 0, first_fail = 0;

    while ((opt = getopt(argc, argv, "kt:i:T:")) != -1) {
        if (opt == 'k') keep_key = 1;
        else if (opt == 't') seconds = atoi(optarg);
        else if (opt == 'i') interval_ms = atoi(optarg);
        else if (opt == 'T') conf = optarg;
        else { fprintf(stderr, "usage: %s [-t s] [-i ms] [-T tcti]\n", argv[0]); return 2; }
    }
    if (!conf)
        conf = "libtcti_tabrm.so.1:/dev/tpmrm0";
    setvbuf(stdout, NULL, _IONBF, 0);
    if (keep_key) {
        TSS2_RC rc = connect_tpm(conf);
        if (rc == TSS2_RC_SUCCESS)
            rc = make_key();
        if (rc == TSS2_RC_SUCCESS)
            rc = Esys_TR_Serialize(ectx, key, &key_blob, &key_blob_len);
        if (rc != TSS2_RC_SUCCESS) {
            printf("FAIL  could not create the signing key: %s\n", Tss2_RC_Decode(rc));
            return 1;
        }
        printf("      signing key created in the TPM; every call now signs with it\n");
    }

    start = now_us();
    end = start + (uint64_t)seconds * 1000000u;
    while (now_us() < end) {
        TSS2_RC rc = ectx ? TSS2_RC_SUCCESS : connect_tpm(conf);
        TPM2B_DIGEST *rnd = NULL;
        uint64_t t;
        calls++;
        if (rc == TSS2_RC_SUCCESS)
            rc = Esys_GetRandom(ectx, ESYS_TR_NONE, ESYS_TR_NONE, ESYS_TR_NONE, 32, &rnd);
        if (rc == TSS2_RC_SUCCESS && keep_key && rnd)
            rc = sign_once(rnd);
        t = now_us();
        if (rc == TSS2_RC_SUCCESS && rnd && rnd->size == 32) {
            if (last_ok) {
                gap = t - last_ok;
                if (gap > worst_gap) worst_gap = gap;
            }
            if (failed && !ok_after_failure)
                printf("      %6.3f s  service back: first good call after the failure\n",
                       (double)(t - start) / 1e6);
            if (failed) ok_after_failure++;
            last_ok = t;
            ok++;
        } else {
            if (!first_fail) first_fail = t;
            failed++;
            if (printed++ < 3)
                printf("      %6.3f s  call failed: %s\n", (double)(t - start) / 1e6,
                       rc ? Tss2_RC_Decode(rc) : "short response");
            if (!keep_key) {
                disconnect();      /* reconnect on the next call */
            } else {
                TSS2_RC r2 = reset_esys();
                /* The crash hit while tabrm was swapping our key out of the
                 * TPM, so the key is gone. A primary key is derived from the
                 * TPM's seed: create it again and check it is the same key. */
                if (r2 == TSS2_RC_SUCCESS && (rc & 0xFFF) == TPM2_RC_REFERENCE_H0) {
                    Esys_Free(key_blob);
                    key_blob = NULL;
                    r2 = make_key();
                    if (r2 == TSS2_RC_SUCCESS)
                        r2 = Esys_TR_Serialize(ectx, key, &key_blob, &key_blob_len);
                    if (r2 == TSS2_RC_SUCCESS) {
                        keys_recreated++;
                        printf("      key was lost in the crash: re-created it, same public key\n");
                    }
                }
                if (r2 != TSS2_RC_SUCCESS && printed < 6) {
                    printed++;
                    printf("      could not restore the session: %s\n", Tss2_RC_Decode(r2));
                }
            }
        }
        Esys_Free(rnd);
        usleep((useconds_t)interval_ms * 1000u);
    }
    if (keep_key && key != ESYS_TR_NONE && ectx)
        Esys_FlushContext(ectx, key);
    disconnect();
    Esys_Free(key_blob);

    printf("      %u calls in %d s: %u good, %u failed; longest gap between good calls %.1f ms\n",
           calls, seconds, ok, failed, (double)worst_gap / 1000.0);
    if (!failed) {
        printf("PASS  heartbeat: no failures\n");
        return 0;
    }
    printf("%s  heartbeat: service %s after the failure (%u good calls since%s)\n",
           ok_after_failure ? "PASS" : "FAIL", ok_after_failure ? "recovered" : "did NOT recover",
           ok_after_failure, !keep_key ? "" : keys_recreated ? ", signing with the re-created, identical key"
                                                  : ", still signing with the key made before the crash");
    return ok_after_failure ? 0 : 1;
}
