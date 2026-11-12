/*
 * A pretend TPM chip for host tests: the FIFO register state machine from
 * the PTP specification (idle -> ready -> reception -> execution ->
 * completion), with a fake clock and fault switches. Finished commands go
 * to an "exec" back end: either a real software TPM (swtpm, see
 * swtpm_link.h) or a scripted stub.
 */
#ifndef TIS_SIM_H
#define TIS_SIM_H

#include <stddef.h>
#include <stdint.h>
#include "tis.h"

#define SIM_BUF 4096

typedef size_t (*sim_exec_fn)(void *ctx, const uint8_t *cmd, size_t len,
                              uint8_t *rsp, size_t cap);

typedef enum { SIM_IDLE, SIM_READY, SIM_RECEPTION, SIM_EXECUTION, SIM_COMPLETION } sim_state;

typedef struct sim_faults {
    int no_device;          /* every register reads 0xFF                   */
    int deny_locality;      /* requestUse is ignored                        */
    int burst_zero;         /* burstCount is always 0                       */
    int never_complete;     /* execution never finishes                     */
    int corrupt_size_once;  /* first read of a response has a bad size      */
    int extra_byte;         /* every response has one byte too many         */
    int expect_stuck;       /* expect never drops after the last byte       */
    int crb;                /* report a CRB interface instead of FIFO       */
    int tpm12;              /* report the TPM 1.2 family                    */
} sim_faults;

typedef struct tis_sim {
    sim_state state;
    int active;               /* active locality, -1 for none */
    uint32_t burst;           /* burstCount the chip offers   */
    uint32_t exec_us;         /* how long a command "runs"    */
    uint64_t now;             /* fake clock, microseconds     */
    uint64_t done_at;
    uint8_t cmd[SIM_BUF];
    size_t cmd_len;
    uint8_t rsp[SIM_BUF];
    size_t rsp_len, rsp_pos;
    int size_corrupted;       /* corrupt_size_once already used */
    sim_exec_fn exec;
    void *exec_ctx;
    sim_faults f;
    /* counters for assertions */
    unsigned go_count, retry_count, cancel_count, max_write;
} tis_sim;

void sim_init(tis_sim *s, sim_exec_fn exec, void *exec_ctx);

/* tis_ops that drive the simulated chip; ctx is the tis_sim. */
extern const tis_ops sim_ops;

#endif
