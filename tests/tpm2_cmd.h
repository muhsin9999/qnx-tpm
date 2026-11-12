/*
 * Hand-built TPM 2.0 commands for the tests (TPM 2.0 Library spec, part 3).
 * Built byte by byte on purpose, so the tests do not depend on a TSS.
 */
#ifndef TPM2_CMD_H
#define TPM2_CMD_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define TPM2_ST_NO_SESSIONS 0x8001u
#define TPM2_ST_SESSIONS    0x8002u
#define TPM2_CC_STARTUP     0x00000144u
#define TPM2_CC_PCR_RESET   0x0000013Du
#define TPM2_CC_GET_RANDOM  0x0000017Bu
#define TPM2_CC_PCR_READ    0x0000017Eu
#define TPM2_CC_PCR_EXTEND  0x00000182u
#define TPM2_RS_PW          0x40000009u
#define TPM2_ALG_SHA256     0x000Bu
#define TPM2_RC_SUCCESS     0x000u
#define TPM2_RC_INITIALIZE  0x100u

static inline size_t put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; return 2; }
static inline size_t put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
    return 4;
}
static inline uint32_t get32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static inline uint16_t get16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }

static inline size_t hdr(uint8_t *b, uint16_t tag, uint32_t cc)
{
    put16(b, tag);
    put32(b + 6, cc);
    return 10;
}
static inline size_t finish(uint8_t *b, size_t n) { put32(b + 2, (uint32_t)n); return n; }

/* An empty password authorization (TPM_RS_PW), as used for PCR commands. */
static inline size_t pw_auth(uint8_t *p)
{
    size_t n = put32(p, 9);         /* authorizationSize */
    n += put32(p + n, TPM2_RS_PW);  /* sessionHandle */
    n += put16(p + n, 0);           /* nonce */
    p[n++] = 0;                     /* sessionAttributes */
    n += put16(p + n, 0);           /* hmac */
    return n;
}

static inline size_t cmd_startup_clear(uint8_t *b)
{
    size_t n = hdr(b, TPM2_ST_NO_SESSIONS, TPM2_CC_STARTUP);
    n += put16(b + n, 0x0000);      /* TPM_SU_CLEAR */
    return finish(b, n);
}

static inline size_t cmd_get_random(uint8_t *b, uint16_t bytes)
{
    size_t n = hdr(b, TPM2_ST_NO_SESSIONS, TPM2_CC_GET_RANDOM);
    n += put16(b + n, bytes);
    return finish(b, n);
}

static inline size_t pcr_select(uint8_t *p, unsigned pcr)
{
    size_t n = put32(p, 1);         /* count */
    n += put16(p + n, TPM2_ALG_SHA256);
    p[n++] = 3;                     /* sizeofSelect */
    p[n] = p[n + 1] = p[n + 2] = 0;
    p[n + pcr / 8] = (uint8_t)(1u << (pcr % 8));
    return n + 3;
}

static inline size_t cmd_pcr_read(uint8_t *b, unsigned pcr)
{
    size_t n = hdr(b, TPM2_ST_NO_SESSIONS, TPM2_CC_PCR_READ);
    n += pcr_select(b + n, pcr);
    return finish(b, n);
}

static inline size_t cmd_pcr_reset(uint8_t *b, unsigned pcr)
{
    size_t n = hdr(b, TPM2_ST_SESSIONS, TPM2_CC_PCR_RESET);
    n += put32(b + n, pcr);
    n += pw_auth(b + n);
    return finish(b, n);
}

static inline size_t cmd_pcr_extend(uint8_t *b, unsigned pcr, const uint8_t digest[32])
{
    size_t n = hdr(b, TPM2_ST_SESSIONS, TPM2_CC_PCR_EXTEND);
    n += put32(b + n, pcr);
    n += pw_auth(b + n);
    n += put32(b + n, 1);           /* TPML_DIGEST_VALUES.count */
    n += put16(b + n, TPM2_ALG_SHA256);
    memcpy(b + n, digest, 32);
    return finish(b, n + 32);
}

static inline uint32_t rsp_code(const uint8_t *r) { return get32(r + 6); }

/* PCR_Read response: header, updateCounter, TPML_PCR_SELECTION (10 bytes
 * for one bank), TPML_DIGEST count, TPM2B size, digest. */
static inline const uint8_t *pcr_read_digest(const uint8_t *r, size_t len)
{
    size_t off = 10 + 4 + 10;
    if (len < off + 4 + 2 + 32 || get32(r + off) != 1 || get16(r + off + 4) != 32)
        return NULL;
    return r + off + 6;
}

#endif
