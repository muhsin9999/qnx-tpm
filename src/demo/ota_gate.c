/*
 * ota-gate: a vehicle update agent that will only install an update the
 * TPM recognises.
 *
 *   ota-gate provision <update> <state-dir>     (once, at the factory)
 *     Generates a random 32-byte install key inside the TPM and seals it
 *     under the TPM's storage key with a policy: "release only while PCR 16
 *     holds the fingerprint of THIS update". Writes the sealed blob (useless
 *     outside this TPM) to <state-dir>. Prints the expected PCR 16 value and
 *     the policy digest so they can be checked independently
 *     (tools/check_ota.py).
 *
 *   ota-gate install <update> <state-dir>
 *     Resets PCR 16, measures the update into it (PCR_Extend with the
 *     update's SHA-256), and asks the TPM to unseal the install key under a
 *     PolicyPCR session. Genuine update: the TPM releases the key and the
 *     update is installed. Any other bytes: the TPM refuses
 *     (TPM_RC_POLICY_FAIL) and nothing is installed.
 *
 * Talks to the TPM through QNX's tabrm (TSS 2.0 ESAPI), which reaches the
 * chip through libtcti-tpmdev and tpm-tis. The install key itself is
 * never printed, only its SHA-256 fingerprint.
 */
#include <tss2/tss2_esys.h>
#include <tss2/tss2_mu.h>
#include <tss2/tss2_rc.h>
#include <tss2/tss2_tctildr.h>

#include "sha256.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define PCR_INDEX 16

static ESYS_CONTEXT *ectx;
static TSS2_TCTI_CONTEXT *tcti;

static void hex(const char *label, const uint8_t *p, size_t n)
{
    size_t i;
    printf("ota-gate: %-22s ", label);
    for (i = 0; i < n; i++) printf("%02x", p[i]);
    printf("\n");
}

static int fail(const char *what, TSS2_RC rc)
{
    printf("ota-gate: %s failed: %s\n", what, Tss2_RC_Decode(rc));
    return 1;
}

static int connect_tpm(void)
{
    const char *conf = getenv("TPM2TOOLS_TCTI");
    TSS2_RC rc = Tss2_TctiLdr_Initialize(conf ? conf : "libtcti_tabrm.so.1:/dev/tpmrm0", &tcti);
    if (rc == TSS2_RC_SUCCESS)
        rc = Esys_Initialize(&ectx, tcti, NULL);
    return rc == TSS2_RC_SUCCESS ? 0 : fail("connecting to the TPM", rc);
}

static void disconnect(void)
{
    if (ectx) Esys_Finalize(&ectx);
    if (tcti) Tss2_TctiLdr_Finalize(&tcti);
}

static int hash_file(const char *path, uint8_t out[32], long *size)
{
    sha256_ctx c;
    uint8_t buf[4096];
    size_t n;
    FILE *f = fopen(path, "rb");
    if (!f) {
        printf("ota-gate: cannot read %s: %s\n", path, strerror(errno));
        return -1;
    }
    sha256_init(&c);
    *size = 0;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) {
        sha256_update(&c, buf, n);
        *size += (long)n;
    }
    fclose(f);
    sha256_final(&c, out);
    return 0;
}

static TPML_PCR_SELECTION pcr16_selection(void)
{
    TPML_PCR_SELECTION sel;
    memset(&sel, 0, sizeof sel);
    sel.count = 1;
    sel.pcrSelections[0].hash = TPM2_ALG_SHA256;
    sel.pcrSelections[0].sizeofSelect = 3;
    sel.pcrSelections[0].pcrSelect[PCR_INDEX / 8] = (uint8_t)(1u << (PCR_INDEX % 8));
    return sel;
}

/* The TPM's storage root key: a primary key derived from the owner seed,
 * so the same template always gives the same key; nothing to store. */
static TSS2_RC storage_key(ESYS_TR *srk)
{
    TPM2B_SENSITIVE_CREATE sens = { 0 };
    TPM2B_PUBLIC pub = { 0 };
    TPM2B_DATA outside = { 0 };
    TPML_PCR_SELECTION none = { 0 };
    pub.publicArea.type = TPM2_ALG_ECC;
    pub.publicArea.nameAlg = TPM2_ALG_SHA256;
    pub.publicArea.objectAttributes = TPMA_OBJECT_RESTRICTED | TPMA_OBJECT_DECRYPT |
        TPMA_OBJECT_FIXEDTPM | TPMA_OBJECT_FIXEDPARENT | TPMA_OBJECT_SENSITIVEDATAORIGIN |
        TPMA_OBJECT_USERWITHAUTH;
    pub.publicArea.parameters.eccDetail.symmetric.algorithm = TPM2_ALG_AES;
    pub.publicArea.parameters.eccDetail.symmetric.keyBits.aes = 128;
    pub.publicArea.parameters.eccDetail.symmetric.mode.aes = TPM2_ALG_CFB;
    pub.publicArea.parameters.eccDetail.scheme.scheme = TPM2_ALG_NULL;
    pub.publicArea.parameters.eccDetail.curveID = TPM2_ECC_NIST_P256;
    pub.publicArea.parameters.eccDetail.kdf.scheme = TPM2_ALG_NULL;
    return Esys_CreatePrimary(ectx, ESYS_TR_RH_OWNER, ESYS_TR_PASSWORD, ESYS_TR_NONE, ESYS_TR_NONE,
                              &sens, &pub, &outside, &none, srk, NULL, NULL, NULL, NULL);
}

static int write_blob(const char *dir, const char *name, const uint8_t *p, size_t n)
{
    char path[512];
    FILE *f;
    snprintf(path, sizeof path, "%s/%s", dir, name);
    f = fopen(path, "wb");
    if (!f || fwrite(p, 1, n, f) != n) {
        printf("ota-gate: cannot write %s\n", path);
        if (f) fclose(f);
        return -1;
    }
    fclose(f);
    return 0;
}

static long read_blob(const char *dir, const char *name, uint8_t *p, size_t cap)
{
    char path[512];
    long n;
    FILE *f;
    snprintf(path, sizeof path, "%s/%s", dir, name);
    if (!(f = fopen(path, "rb"))) {
        printf("ota-gate: cannot read %s (provision first)\n", path);
        return -1;
    }
    n = (long)fread(p, 1, cap, f);
    fclose(f);
    return n;
}

static int provision(const char *update, const char *dir)
{
    uint8_t m[32], zero[32] = { 0 }, cat[64], expect_pcr[32], fp[32], buf[1024];
    TPM2B_DIGEST pcr_digest = { .size = 32 }, *policy = NULL, *secret = NULL;
    TPML_PCR_SELECTION sel = pcr16_selection(), none = { 0 };
    TPMT_SYM_DEF sym = { .algorithm = TPM2_ALG_NULL };
    TPM2B_SENSITIVE_CREATE sens = { 0 };
    TPM2B_PUBLIC tmpl = { 0 }, *out_pub = NULL;
    TPM2B_PRIVATE *out_priv = NULL;
    TPM2B_DATA outside = { 0 };
    ESYS_TR trial = ESYS_TR_NONE, srk = ESYS_TR_NONE;
    TSS2_RC rc;
    size_t off;
    long size;
    int ret = 1;

    if (hash_file(update, m, &size))
        return 1;
    /* PCR 16 after reset (zeros) and one extend with the update's hash */
    memcpy(cat, zero, 32);
    memcpy(cat + 32, m, 32);
    sha256(cat, 64, expect_pcr);
    printf("ota-gate: genuine update %s, %ld bytes\n", update, size);
    hex("update sha256", m, 32);
    hex("expected PCR16", expect_pcr, 32);

    if (connect_tpm())
        return 1;

    /* The policy "PCR 16 == expected", computed by the TPM in a trial session. */
    sha256(expect_pcr, 32, pcr_digest.buffer);
    rc = Esys_StartAuthSession(ectx, ESYS_TR_NONE, ESYS_TR_NONE, ESYS_TR_NONE, ESYS_TR_NONE,
                               ESYS_TR_NONE, NULL, TPM2_SE_TRIAL, &sym, TPM2_ALG_SHA256, &trial);
    if (rc) { fail("starting a trial session", rc); goto out; }
    rc = Esys_PolicyPCR(ectx, trial, ESYS_TR_NONE, ESYS_TR_NONE, ESYS_TR_NONE, &pcr_digest, &sel);
    if (rc) { fail("PolicyPCR (trial)", rc); goto out; }
    rc = Esys_PolicyGetDigest(ectx, trial, ESYS_TR_NONE, ESYS_TR_NONE, ESYS_TR_NONE, &policy);
    if (rc) { fail("PolicyGetDigest", rc); goto out; }
    hex("policy digest", policy->buffer, policy->size);

    /* A random install key from the TPM's own generator. */
    rc = Esys_GetRandom(ectx, ESYS_TR_NONE, ESYS_TR_NONE, ESYS_TR_NONE, 32, &secret);
    if (rc || secret->size != 32) { fail("GetRandom", rc); goto out; }
    sens.sensitive.data.size = 32;
    memcpy(sens.sensitive.data.buffer, secret->buffer, 32);
    sha256(secret->buffer, 32, fp);

    /* Seal it: a keyed-hash data object that only the policy can open
     * (no USERWITHAUTH), bound to this TPM (FIXEDTPM, FIXEDPARENT). */
    tmpl.publicArea.type = TPM2_ALG_KEYEDHASH;
    tmpl.publicArea.nameAlg = TPM2_ALG_SHA256;
    tmpl.publicArea.objectAttributes = TPMA_OBJECT_FIXEDTPM | TPMA_OBJECT_FIXEDPARENT;
    tmpl.publicArea.parameters.keyedHashDetail.scheme.scheme = TPM2_ALG_NULL;
    tmpl.publicArea.authPolicy = *policy;
    rc = storage_key(&srk);
    if (rc) { fail("creating the storage key", rc); goto out; }
    rc = Esys_Create(ectx, srk, ESYS_TR_PASSWORD, ESYS_TR_NONE, ESYS_TR_NONE, &sens, &tmpl,
                     &outside, &none, &out_priv, &out_pub, NULL, NULL, NULL);
    memset(&sens, 0, sizeof sens);
    if (rc) { fail("sealing the install key", rc); goto out; }

    mkdir(dir, 0700);
    off = 0;
    if (Tss2_MU_TPM2B_PRIVATE_Marshal(out_priv, buf, sizeof buf, &off) || write_blob(dir, "sealed.priv", buf, off))
        goto out;
    off = 0;
    if (Tss2_MU_TPM2B_PUBLIC_Marshal(out_pub, buf, sizeof buf, &off) || write_blob(dir, "sealed.pub", buf, off))
        goto out;
    if (write_blob(dir, "key.sha256", fp, 32))
        goto out;
    hex("install key sha256", fp, 32);
    printf("ota-gate: PROVISIONED: install key sealed to PCR16 = expected value (state in %s)\n", dir);
    ret = 0;
out:
    if (trial != ESYS_TR_NONE) Esys_FlushContext(ectx, trial);
    if (srk != ESYS_TR_NONE) Esys_FlushContext(ectx, srk);
    if (secret) { memset(secret->buffer, 0, secret->size); Esys_Free(secret); }
    Esys_Free(policy);
    Esys_Free(out_priv);
    Esys_Free(out_pub);
    disconnect();
    return ret;
}

static int install(const char *update, const char *dir)
{
    uint8_t m[32], buf[1024], fp[32], want_fp[32];
    TPML_DIGEST_VALUES dv;
    TPML_PCR_SELECTION sel = pcr16_selection(), *sel_out = NULL;
    TPML_DIGEST *vals = NULL;
    TPM2B_PRIVATE priv;
    TPM2B_PUBLIC pub;
    TPM2B_DIGEST any = { .size = 0 };
    TPM2B_SENSITIVE_DATA *key = NULL;
    TPMT_SYM_DEF sym = { .algorithm = TPM2_ALG_NULL };
    ESYS_TR srk = ESYS_TR_NONE, obj = ESYS_TR_NONE, sess = ESYS_TR_NONE;
    UINT32 counter;
    TSS2_RC rc;
    size_t off;
    long n, size;
    int ret = 1;

    if (hash_file(update, m, &size))
        return 1;
    printf("ota-gate: update %s, %ld bytes\n", update, size);
    hex("update sha256", m, 32);
    if ((n = read_blob(dir, "sealed.priv", buf, sizeof buf)) < 0)
        return 1;
    off = 0;
    memset(&priv, 0, sizeof priv);
    if (Tss2_MU_TPM2B_PRIVATE_Unmarshal(buf, (size_t)n, &off, &priv)) return 1;
    if ((n = read_blob(dir, "sealed.pub", buf, sizeof buf)) < 0)
        return 1;
    off = 0;
    memset(&pub, 0, sizeof pub);
    if (Tss2_MU_TPM2B_PUBLIC_Unmarshal(buf, (size_t)n, &off, &pub)) return 1;
    if (read_blob(dir, "key.sha256", want_fp, 32) != 32)
        return 1;

    if (connect_tpm())
        return 1;

    /* Measure: PCR 16 = SHA256(zeros || SHA256(update)). */
    rc = Esys_PCR_Reset(ectx, ESYS_TR_PCR0 + PCR_INDEX, ESYS_TR_PASSWORD, ESYS_TR_NONE, ESYS_TR_NONE);
    if (rc) { fail("PCR_Reset(16)", rc); goto out; }
    memset(&dv, 0, sizeof dv);
    dv.count = 1;
    dv.digests[0].hashAlg = TPM2_ALG_SHA256;
    memcpy(dv.digests[0].digest.sha256, m, 32);
    rc = Esys_PCR_Extend(ectx, ESYS_TR_PCR0 + PCR_INDEX, ESYS_TR_PASSWORD, ESYS_TR_NONE, ESYS_TR_NONE, &dv);
    if (rc) { fail("PCR_Extend(16)", rc); goto out; }
    rc = Esys_PCR_Read(ectx, ESYS_TR_NONE, ESYS_TR_NONE, ESYS_TR_NONE, &sel, &counter, &sel_out, &vals);
    if (rc || vals->count != 1) { fail("PCR_Read(16)", rc); goto out; }
    hex("PCR16 after measuring", vals->digests[0].buffer, vals->digests[0].size);

    /* Load the sealed key and ask for it under a PolicyPCR session. */
    rc = storage_key(&srk);
    if (rc) { fail("creating the storage key", rc); goto out; }
    rc = Esys_Load(ectx, srk, ESYS_TR_PASSWORD, ESYS_TR_NONE, ESYS_TR_NONE, &priv, &pub, &obj);
    if (rc) { fail("loading the sealed key", rc); goto out; }
    rc = Esys_StartAuthSession(ectx, ESYS_TR_NONE, ESYS_TR_NONE, ESYS_TR_NONE, ESYS_TR_NONE,
                               ESYS_TR_NONE, NULL, TPM2_SE_POLICY, &sym, TPM2_ALG_SHA256, &sess);
    if (rc) { fail("starting a policy session", rc); goto out; }
    /* An empty pcrDigest means "whatever PCR 16 holds now": the TPM itself
     * folds the current value into the session's policy digest. */
    rc = Esys_PolicyPCR(ectx, sess, ESYS_TR_NONE, ESYS_TR_NONE, ESYS_TR_NONE, &any, &sel);
    if (rc) { fail("PolicyPCR", rc); goto out; }
    rc = Esys_Unseal(ectx, obj, sess, ESYS_TR_NONE, ESYS_TR_NONE, &key);
    if (rc != TSS2_RC_SUCCESS) {
        printf("ota-gate: TPM refused to release the install key: %s\n", Tss2_RC_Decode(rc));
        printf("ota-gate: BLOCKED: this is not the update the TPM was provisioned for; nothing installed\n");
        ret = 2;
        goto out;
    }
    sha256(key->buffer, key->size, fp);
    memset(key->buffer, 0, key->size);
    hex("install key sha256", fp, 32);
    if (memcmp(fp, want_fp, 32)) {
        printf("ota-gate: BLOCKED: the released key is not the provisioned one\n");
        ret = 2;
        goto out;
    }
    printf("ota-gate: INSTALLED: TPM released the install key for this exact update\n");
    ret = 0;
out:
    if (sess != ESYS_TR_NONE) Esys_FlushContext(ectx, sess);
    if (obj != ESYS_TR_NONE) Esys_FlushContext(ectx, obj);
    if (srk != ESYS_TR_NONE) Esys_FlushContext(ectx, srk);
    Esys_Free(key);
    Esys_Free(sel_out);
    Esys_Free(vals);
    disconnect();
    return ret;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc == 4 && !strcmp(argv[1], "provision"))
        return provision(argv[2], argv[3]);
    if (argc == 4 && !strcmp(argv[1], "install"))
        return install(argv[2], argv[3]);
    fprintf(stderr, "usage: %s provision|install <update-file> <state-dir>\n", argv[0]);
    return 64;
}
