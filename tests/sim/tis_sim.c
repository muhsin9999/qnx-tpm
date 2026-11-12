#include "tis_sim.h"
#include "tis_regs.h"

#include <string.h>

#define RC_CANCELED 0x909u

void sim_init(tis_sim *s, sim_exec_fn exec, void *exec_ctx)
{
    memset(s, 0, sizeof *s);
    s->state = SIM_IDLE;
    s->active = -1;
    s->burst = 32;
    s->exec_us = 2000;
    s->exec = exec;
    s->exec_ctx = exec_ctx;
}

static size_t expected_len(const tis_sim *s)
{
    if (s->cmd_len < 6)
        return 0;
    return tis_be32(s->cmd + 2);
}

static int expecting_more(const tis_sim *s)
{
    if (s->state == SIM_READY)
        return 1;
    if (s->state != SIM_RECEPTION)
        return 0;
    if (s->f.expect_stuck)
        return 1;
    return s->cmd_len < 6 || s->cmd_len < expected_len(s);
}

static void tick(tis_sim *s)
{
    if (s->state == SIM_EXECUTION && !s->f.never_complete && s->now >= s->done_at)
        s->state = SIM_COMPLETION;
}

static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

static void canned_error(tis_sim *s, uint32_t rc)
{
    s->rsp[0] = 0x80; s->rsp[1] = 0x01;
    put_be32(s->rsp + 2, 10);
    put_be32(s->rsp + 6, rc);
    s->rsp_len = 10;
}

static uint32_t sts_value(tis_sim *s)
{
    uint32_t v = TIS_STS_VALID;
    uint32_t burst = 0;
    tick(s);
    switch (s->state) {
    case SIM_READY:
        v |= TIS_STS_COMMAND_READY | TIS_STS_EXPECT;
        burst = s->burst;
        break;
    case SIM_RECEPTION:
        if (expecting_more(s))
            v |= TIS_STS_EXPECT;
        burst = s->burst;
        if (burst > SIM_BUF - s->cmd_len)
            burst = (uint32_t)(SIM_BUF - s->cmd_len);
        break;
    case SIM_COMPLETION:
        if (s->rsp_pos < s->rsp_len) {
            size_t left = s->rsp_len - s->rsp_pos;
            v |= TIS_STS_DATA_AVAIL;
            burst = s->burst < left ? s->burst : (uint32_t)left;
        }
        break;
    default:
        break;
    }
    if (s->f.burst_zero)
        burst = 0;
    v |= (burst & TIS_STS_BURST_MASK) << TIS_STS_BURST_SHIFT;
    v |= (uint32_t)(s->f.tpm12 ? 0 : TIS_STS_FAMILY_TPM2) << TIS_STS_FAMILY_SHIFT;
    return v;
}

static void run_command(tis_sim *s)
{
    s->go_count++;
    s->rsp_len = s->exec(s->exec_ctx, s->cmd, s->cmd_len, s->rsp, sizeof s->rsp);
    if (s->rsp_len < 10)
        canned_error(s, 0x101); /* TPM_RC_FAILURE */
    if (s->f.extra_byte && s->rsp_len < sizeof s->rsp)
        s->rsp[s->rsp_len++] = 0xEE;
    s->rsp_pos = 0;
    s->state = SIM_EXECUTION;
    s->done_at = s->now + s->exec_us;
}

static int sim_read(void *ctx, unsigned loc, uint32_t reg, void *buf, size_t len)
{
    tis_sim *s = ctx;
    uint8_t *out = buf;
    size_t i;

    if (s->f.no_device) {
        memset(buf, 0xFF, len);
        return 0;
    }
    if (reg == TIS_ACCESS) {
        uint8_t v = TIS_ACCESS_VALID;
        if (s->active == (int)loc)
            v |= TIS_ACCESS_ACTIVE;
        out[0] = v;
        return 0;
    }
    if (reg == TIS_DID_VID) {
        uint32_t v = 0x00011AF4u; /* fake ids */
        for (i = 0; i < len && i < 4; i++) out[i] = (uint8_t)(v >> (8 * i));
        return 0;
    }
    if (reg == TIS_RID) { out[0] = 0x01; return 0; }
    if (reg == TIS_INTERFACE_ID) {
        uint32_t v = s->f.crb ? TIS_IFTYPE_CRB : TIS_IFTYPE_FIFO_PTP;
        for (i = 0; i < len && i < 4; i++) out[i] = (uint8_t)(v >> (8 * i));
        return 0;
    }
    if (s->active != (int)loc) { /* other localities read as all ones */
        memset(buf, 0xFF, len);
        return 0;
    }
    if (reg == TIS_STS) {
        uint32_t v = sts_value(s);
        for (i = 0; i < len && i < 4; i++) out[i] = (uint8_t)(v >> (8 * i));
        return 0;
    }
    if (reg == TIS_DATA_FIFO) {
        tick(s);
        for (i = 0; i < len; i++) {
            uint8_t b = 0xFF;
            if (s->state == SIM_COMPLETION && s->rsp_pos < s->rsp_len) {
                b = s->rsp[s->rsp_pos];
                /* corrupt the size field on the first attempt only */
                if (s->f.corrupt_size_once && !s->size_corrupted && s->rsp_pos == 5)
                    b ^= 0x40;
                s->rsp_pos++;
            }
            out[i] = b;
        }
        return 0;
    }
    memset(buf, 0, len);
    return 0;
}

static int sim_write(void *ctx, unsigned loc, uint32_t reg, const void *buf, size_t len)
{
    tis_sim *s = ctx;
    const uint8_t *in = buf;
    size_t i;

    if (s->f.no_device)
        return 0;
    if (reg == TIS_ACCESS) {
        if (in[0] & TIS_ACCESS_REQUEST_USE) {
            if (!s->f.deny_locality && s->active < 0)
                s->active = (int)loc;
        } else if (in[0] & TIS_ACCESS_ACTIVE) {
            if (s->active == (int)loc) {
                s->active = -1;
                if (s->state != SIM_EXECUTION)
                    s->state = SIM_IDLE;
            }
        }
        return 0;
    }
    if (s->active != (int)loc)
        return 0;
    if (reg == TIS_STS) {
        uint32_t v = 0;
        for (i = 0; i < len && i < 4; i++) v |= (uint32_t)in[i] << (8 * i);
        tick(s);
        if (v & TIS_STS_COMMAND_CANCEL) {
            s->cancel_count++;
            if (s->state == SIM_EXECUTION) {
                canned_error(s, RC_CANCELED);
                s->rsp_pos = 0;
                s->state = SIM_COMPLETION;
            }
        }
        if (v & TIS_STS_COMMAND_READY) {
            if (s->state != SIM_EXECUTION) {
                s->state = SIM_READY;
                s->cmd_len = 0;
                s->rsp_len = s->rsp_pos = 0;
            }
        }
        if ((v & TIS_STS_GO) && s->state == SIM_RECEPTION && s->cmd_len >= 10
            && s->cmd_len == expected_len(s))
            run_command(s);
        if ((v & TIS_STS_RESPONSE_RETRY) && s->state == SIM_COMPLETION) {
            s->retry_count++;
            if (s->f.corrupt_size_once)
                s->size_corrupted = 1;
            s->rsp_pos = 0;
        }
        return 0;
    }
    if (reg == TIS_DATA_FIFO) {
        if (len > s->max_write)
            s->max_write = (unsigned)len;
        for (i = 0; i < len; i++) {
            if (s->state == SIM_READY)
                s->state = SIM_RECEPTION;
            if (s->state != SIM_RECEPTION || s->cmd_len >= SIM_BUF)
                continue; /* the chip drops what it cannot take */
            s->cmd[s->cmd_len++] = in[i];
        }
        return 0;
    }
    return 0;
}

static uint64_t sim_now(void *ctx) { return ((tis_sim *)ctx)->now; }
static void sim_sleep(void *ctx, uint32_t us) { ((tis_sim *)ctx)->now += us ? us : 1; }

const tis_ops sim_ops = { sim_read, sim_write, sim_now, sim_sleep };
