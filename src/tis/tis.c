/*
 * TPM 2.0 FIFO ("TIS") protocol, following the TCG PC Client Platform TPM
 * Profile (PTP) Specification, section 5.5.2 ("FIFO Interface") and the
 * state machine in table 22.
 *
 * Sending a command:
 *   1. own a locality         (TPM_ACCESS.requestUse -> activeLocality)
 *   2. make the TPM ready     (TPM_STS.commandReady)
 *   3. write the command into TPM_DATA_FIFO, never more than burstCount
 *      bytes at a time; TPM_STS.expect stays 1 until the last byte
 *   4. start it               (TPM_STS.tpmGo)
 * Reading the answer:
 *   5. wait for TPM_STS.dataAvail
 *   6. read the 10 byte header, which holds the response size, then the rest
 *   7. dataAvail must now be 0; hand the buffer back (commandReady)
 * If the response looks wrong we ask the TPM to send it again once
 * (TPM_STS.responseRetry) before giving up.
 */
#include "tis.h"
#include "tis_regs.h"

#include <string.h>

static int rd8(tis_dev *d, uint32_t reg, uint8_t *v)
{
    return d->ops->read(d->ctx, d->locality, reg, v, 1) ? TIS_E_IO : TIS_OK;
}

static int wr8(tis_dev *d, uint32_t reg, uint8_t v)
{
    return d->ops->write(d->ctx, d->locality, reg, &v, 1) ? TIS_E_IO : TIS_OK;
}

static int rd32(tis_dev *d, uint32_t reg, uint32_t *v)
{
    uint8_t b[4];
    if (d->ops->read(d->ctx, d->locality, reg, b, 4))
        return TIS_E_IO;
    /* registers are little endian */
    *v = (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
    return TIS_OK;
}

static int wr32(tis_dev *d, uint32_t reg, uint32_t v)
{
    uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
    return d->ops->write(d->ctx, d->locality, reg, b, 4) ? TIS_E_IO : TIS_OK;
}

static int read_sts(tis_dev *d, uint32_t *sts)
{
    int rc = rd32(d, TIS_STS, sts);
    if (rc == TIS_OK && *sts == 0xFFFFFFFFu)
        return TIS_E_NODEV;
    return rc;
}

/* Poll fast at first (most TPM steps finish in microseconds), then back off
 * to 1 ms so a long command (key generation) does not burn the CPU. */
static void backoff(tis_dev *d, uint64_t start)
{
    uint64_t waited = d->ops->now_us(d->ctx) - start;
    d->ops->sleep_us(d->ctx, waited < 2000 ? d->poll_us : 1000);
}

/* Poll TPM_STS until (sts & mask) == want, or timeout. */
static int wait_sts(tis_dev *d, uint32_t mask, uint32_t want, uint32_t timeout_ms, uint32_t *out)
{
    uint64_t start = d->ops->now_us(d->ctx);
    uint64_t end = start + (uint64_t)timeout_ms * 1000u;
    for (;;) {
        uint32_t sts;
        int rc = read_sts(d, &sts);
        if (rc)
            return rc;
        if ((sts & mask) == want) {
            if (out)
                *out = sts;
            return TIS_OK;
        }
        if (d->ops->now_us(d->ctx) >= end) {
            d->stats.timeouts++;
            return TIS_E_TIMEOUT;
        }
        backoff(d, start);
    }
}

/* Wait until the TPM accepts (or offers) at least one byte. */
static int wait_burst(tis_dev *d, uint32_t *burst)
{
    uint64_t start = d->ops->now_us(d->ctx);
    uint64_t end = start + (uint64_t)d->t.a_ms * 1000u;
    for (;;) {
        uint32_t sts;
        int rc = read_sts(d, &sts);
        if (rc)
            return rc;
        *burst = (sts >> TIS_STS_BURST_SHIFT) & TIS_STS_BURST_MASK;
        if (*burst)
            return TIS_OK;
        if (d->ops->now_us(d->ctx) >= end) {
            d->stats.timeouts++;
            return TIS_E_TIMEOUT;
        }
        backoff(d, start);
    }
}

int tis_init(tis_dev *d, const tis_ops *ops, void *ctx, unsigned locality)
{
    uint32_t id, sts;
    uint8_t rid;
    int rc;

    if (locality > TIS_MAX_LOCALITY)
        return TIS_E_LOCALITY;
    memset(d, 0, sizeof *d);
    d->ops = ops;
    d->ctx = ctx;
    d->locality = locality;
    d->poll_us = 20;
    d->t.a_ms = TIS_TIMEOUT_A_MS;
    d->t.b_ms = TIS_TIMEOUT_B_MS;
    d->t.c_ms = TIS_TIMEOUT_C_MS;
    d->t.cmd_ms = 120000; /* key generation on a slow TPM can take a while */

    if ((rc = rd32(d, TIS_DID_VID, &d->did_vid)))
        return rc;
    if (d->did_vid == 0 || d->did_vid == 0xFFFFFFFFu)
        return TIS_E_NODEV;
    if ((rc = rd8(d, TIS_RID, &rid)))
        return rc;
    d->rid = rid;
    if ((rc = rd32(d, TIS_INTERFACE_ID, &id)))
        return rc;
    d->iftype = (uint8_t)(id & 0xF);
    if (d->iftype == TIS_IFTYPE_CRB)
        return TIS_E_IFTYPE;

    /* Only TPM 2.0 is supported. The family field is valid when we own the
     * locality, so check it after taking it once. */
    if ((rc = tis_request_locality(d)))
        return rc;
    if ((rc = read_sts(d, &sts)))
        return rc;
    if (((sts >> TIS_STS_FAMILY_SHIFT) & TIS_STS_FAMILY_MASK) != TIS_STS_FAMILY_TPM2)
        return TIS_E_IFTYPE;
    return TIS_OK;
}

int tis_request_locality(tis_dev *d)
{
    uint64_t start, end;
    uint8_t acc;
    int rc;

    if (d->has_locality)
        return TIS_OK;
    if ((rc = rd8(d, TIS_ACCESS, &acc)))
        return rc;
    if (acc == 0xFF)
        return TIS_E_NODEV;
    if ((acc & (TIS_ACCESS_VALID | TIS_ACCESS_ACTIVE)) == (TIS_ACCESS_VALID | TIS_ACCESS_ACTIVE)) {
        d->has_locality = 1;
        return TIS_OK;
    }
    if ((rc = wr8(d, TIS_ACCESS, TIS_ACCESS_REQUEST_USE)))
        return rc;
    start = d->ops->now_us(d->ctx);
    end = start + (uint64_t)d->t.a_ms * 1000u;
    for (;;) {
        if ((rc = rd8(d, TIS_ACCESS, &acc)))
            return rc;
        if ((acc & (TIS_ACCESS_VALID | TIS_ACCESS_ACTIVE)) == (TIS_ACCESS_VALID | TIS_ACCESS_ACTIVE)) {
            d->has_locality = 1;
            return TIS_OK;
        }
        if (d->ops->now_us(d->ctx) >= end) {
            d->stats.timeouts++;
            return TIS_E_LOCALITY;
        }
        backoff(d, start);
    }
}

int tis_release_locality(tis_dev *d)
{
    if (!d->has_locality)
        return TIS_OK;
    d->has_locality = 0;
    return wr8(d, TIS_ACCESS, TIS_ACCESS_ACTIVE);
}

int tis_abort(tis_dev *d)
{
    if (!d->has_locality)
        return TIS_OK;
    return wr32(d, TIS_STS, TIS_STS_COMMAND_READY);
}

int tis_cancel(tis_dev *d)
{
    d->stats.cancels++;
    return wr32(d, TIS_STS, TIS_STS_COMMAND_CANCEL);
}

int tis_send(tis_dev *d, const uint8_t *cmd, size_t len)
{
    uint32_t sts, burst;
    size_t sent = 0;
    int rc;

    if (len < TPM2_HEADER_SIZE || tis_be32(cmd + 2) != len)
        return TIS_E_SIZE;
    if ((rc = tis_request_locality(d)))
        return rc;

    /* Make sure the TPM is ready for a new command. */
    if ((rc = read_sts(d, &sts)))
        return rc;
    if (!(sts & TIS_STS_COMMAND_READY)) {
        if ((rc = wr32(d, TIS_STS, TIS_STS_COMMAND_READY)))
            return rc;
        if ((rc = wait_sts(d, TIS_STS_COMMAND_READY, TIS_STS_COMMAND_READY, d->t.b_ms, NULL)))
            return rc;
    }

    /* All bytes but the last, in bursts; the TPM must keep asking for more. */
    while (sent < len - 1) {
        size_t n;
        if ((rc = wait_burst(d, &burst)))
            return rc;
        n = len - 1 - sent;
        if (n > burst)
            n = burst;
        if (d->ops->write(d->ctx, d->locality, TIS_DATA_FIFO, cmd + sent, n))
            return TIS_E_IO;
        sent += n;
        if ((rc = wait_sts(d, TIS_STS_VALID, TIS_STS_VALID, d->t.c_ms, &sts)))
            return rc;
        if (!(sts & TIS_STS_EXPECT))
            return TIS_E_PROTO;   /* TPM thinks the command already ended */
    }

    /* Last byte: now the TPM must stop expecting data. */
    if ((rc = wait_burst(d, &burst)))
        return rc;
    if (d->ops->write(d->ctx, d->locality, TIS_DATA_FIFO, cmd + len - 1, 1))
        return TIS_E_IO;
    if ((rc = wait_sts(d, TIS_STS_VALID, TIS_STS_VALID, d->t.c_ms, &sts)))
        return rc;
    if (sts & TIS_STS_EXPECT)
        return TIS_E_PROTO;   /* TPM wants more bytes than the header said */

    return wr32(d, TIS_STS, TIS_STS_GO);
}

static int read_fifo(tis_dev *d, uint8_t *buf, size_t len)
{
    size_t got = 0;
    while (got < len) {
        uint32_t burst, sts;
        size_t n;
        int rc = read_sts(d, &sts);
        if (rc)
            return rc;
        /* The TPM says it has nothing more, but the header promised more. */
        if ((sts & TIS_STS_VALID) && !(sts & TIS_STS_DATA_AVAIL))
            return TIS_E_PROTO;
        if ((rc = wait_burst(d, &burst)))
            return rc;
        n = len - got;
        if (n > burst)
            n = burst;
        if (d->ops->read(d->ctx, d->locality, TIS_DATA_FIFO, buf + got, n))
            return TIS_E_IO;
        got += n;
    }
    return TIS_OK;
}

static int recv_once(tis_dev *d, uint8_t *rsp, size_t cap, size_t *rsp_len)
{
    uint32_t size, sts;
    int rc;

    if (cap < TPM2_HEADER_SIZE)
        return TIS_E_SIZE;
    if ((rc = read_fifo(d, rsp, TPM2_HEADER_SIZE)))
        return rc;
    size = tis_be32(rsp + 2);
    if (size < TPM2_HEADER_SIZE)
        return TIS_E_PROTO;
    if (size > cap)
        return TIS_E_SIZE;
    if ((rc = read_fifo(d, rsp + TPM2_HEADER_SIZE, size - TPM2_HEADER_SIZE)))
        return rc;
    /* Everything read: the TPM must have nothing left for us. */
    if ((rc = wait_sts(d, TIS_STS_VALID, TIS_STS_VALID, d->t.c_ms, &sts)))
        return rc;
    if (sts & TIS_STS_DATA_AVAIL)
        return TIS_E_PROTO;
    *rsp_len = size;
    return TIS_OK;
}

int tis_recv(tis_dev *d, uint8_t *rsp, size_t cap, size_t *rsp_len)
{
    int rc, attempt;

    for (attempt = 0;; attempt++) {
        rc = wait_sts(d, TIS_STS_VALID | TIS_STS_DATA_AVAIL,
                      TIS_STS_VALID | TIS_STS_DATA_AVAIL, d->t.cmd_ms, NULL);
        if (rc)
            return rc;
        rc = recv_once(d, rsp, cap, rsp_len);
        if (rc != TIS_E_PROTO || attempt == 1)
            break;
        /* Garbled response: ask the TPM to send the same one again. */
        d->stats.retries++;
        if ((rc = wr32(d, TIS_STS, TIS_STS_RESPONSE_RETRY)))
            return rc;
    }
    if (rc == TIS_OK)
        rc = wr32(d, TIS_STS, TIS_STS_COMMAND_READY); /* release the buffer */
    return rc;
}

int tis_transact(tis_dev *d, const uint8_t *cmd, size_t len,
                 uint8_t *rsp, size_t cap, size_t *rsp_len)
{
    int rc = tis_send(d, cmd, len);
    if (rc == TIS_OK)
        rc = tis_recv(d, rsp, cap, rsp_len);
    if (rc == TIS_OK) {
        d->stats.commands++;
    } else {
        d->stats.errors++;
        if (rc != TIS_E_NODEV && rc != TIS_E_LOCALITY)
            (void)tis_abort(d);
    }
    return rc;
}

const char *tis_strerror(int err)
{
    switch (err) {
    case TIS_OK:         return "ok";
    case TIS_E_NODEV:    return "no TPM at this address";
    case TIS_E_LOCALITY: return "TPM did not grant the locality";
    case TIS_E_TIMEOUT:  return "TPM timed out";
    case TIS_E_PROTO:    return "TPM broke the FIFO protocol";
    case TIS_E_SIZE:     return "command or response size invalid";
    case TIS_E_IO:       return "register access failed";
    case TIS_E_IFTYPE:   return "not a TPM 2.0 FIFO interface";
    default:             return "unknown error";
    }
}
