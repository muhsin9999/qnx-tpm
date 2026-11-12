/*
 * TPM 2.0 FIFO ("TIS") protocol driver core.
 *
 * This file knows the protocol only. It touches the chip through the
 * small set of functions in tis_ops, so the same code runs:
 *   - on QNX, against the memory-mapped registers (src/driver/hw_mmio.c)
 *   - on a Linux PC, against a simulated chip in the tests (tests/sim/)
 */
#ifndef TIS_H
#define TIS_H

#include <stddef.h>
#include <stdint.h>

/* Errors are negative; 0 is success. */
enum {
    TIS_OK          = 0,
    TIS_E_NODEV     = -1, /* nothing answers at the register address        */
    TIS_E_LOCALITY  = -2, /* the TPM did not grant us the locality          */
    TIS_E_TIMEOUT   = -3, /* the TPM did not reach the expected state       */
    TIS_E_PROTO     = -4, /* the TPM broke the FIFO protocol                */
    TIS_E_SIZE      = -5, /* command or response does not fit / is invalid  */
    TIS_E_IO        = -6, /* the register access itself failed              */
    TIS_E_IFTYPE    = -7  /* the device is not a FIFO interface (e.g. CRB)  */
};

typedef struct tis_ops {
    /* Read or write len bytes starting at register reg of the locality.
     * Return 0 on success, non-zero on failure. Writes to TIS_DATA_FIFO
     * push the bytes one after another into the same register. */
    int (*read)(void *ctx, unsigned locality, uint32_t reg, void *buf, size_t len);
    int (*write)(void *ctx, unsigned locality, uint32_t reg, const void *buf, size_t len);
    /* Monotonic microseconds, and a sleep. */
    uint64_t (*now_us)(void *ctx);
    void (*sleep_us)(void *ctx, uint32_t us);
} tis_ops;

typedef struct tis_timeouts {
    uint32_t a_ms, b_ms, c_ms;
    uint32_t cmd_ms;   /* longest wait for a command to finish executing */
} tis_timeouts;

typedef struct tis_stats {
    uint64_t commands;   /* commands completed                       */
    uint64_t retries;    /* responses re-read after a protocol error  */
    uint64_t timeouts;
    uint64_t errors;     /* any failed transaction                    */
    uint64_t cancels;
} tis_stats;

typedef struct tis_dev {
    const tis_ops *ops;
    void *ctx;
    unsigned locality;
    int has_locality;
    uint32_t poll_us;          /* sleep between register polls */
    tis_timeouts t;
    uint32_t did_vid;
    uint8_t rid;
    uint8_t iftype;
    tis_stats stats;
} tis_dev;

/* Probe the chip. Fills did_vid, rid and iftype. */
int tis_init(tis_dev *d, const tis_ops *ops, void *ctx, unsigned locality);

int tis_request_locality(tis_dev *d);
int tis_release_locality(tis_dev *d);

/* Send one complete command and start it (tpmGo). */
int tis_send(tis_dev *d, const uint8_t *cmd, size_t len);

/* Wait for the response of the command just sent and read it. */
int tis_recv(tis_dev *d, uint8_t *rsp, size_t cap, size_t *rsp_len);

/* tis_send + tis_recv, returning the TPM to the ready state on any error. */
int tis_transact(tis_dev *d, const uint8_t *cmd, size_t len,
                 uint8_t *rsp, size_t cap, size_t *rsp_len);

/* Ask the TPM to abort the command it is executing. */
int tis_cancel(tis_dev *d);

/* Put the TPM back into the ready state (drops any half-sent command). */
int tis_abort(tis_dev *d);

const char *tis_strerror(int err);

/* Big-endian helpers shared by the driver and tests. */
static inline uint32_t tis_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static inline uint16_t tis_be16(const uint8_t *p)
{
    return (uint16_t)(((unsigned)p[0] << 8) | p[1]);
}

#define TPM2_HEADER_SIZE 10u

#endif
