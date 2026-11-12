/*
 * tpm-regtrace: record every register access the TIS core makes for real
 * TPM commands, with timestamps, on QNX. It maps the chip's registers itself
 * (run it before tpm-tis starts, or with tpm-tis stopped) and wraps the
 * driver's own MMIO access functions with a logger, so what it records is
 * exactly what tpm-tis does on the bus.
 *
 * Output, one line per access:
 *   REG <phase> <t_us> <R|W> <register> <len> <value or bytes>
 * Phases: probe (tis_init), startup (TPM2_Startup), getrandom (GetRandom(16)).
 * tools/regtrace_export.py turns the lines into the architecture page's data.
 *
 * usage: tpm-regtrace [-a phys_addr]
 */
#include "tis.h"
#include "tis_regs.h"
#include "hw_mmio.h"
#include "tpm2_cmd.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MAX_REC 6000

typedef struct rec {
    const char *phase;
    uint64_t t;
    char op;
    uint32_t reg;
    size_t len;
    uint8_t b[64];
} rec;

static rec recs[MAX_REC];
static unsigned nrec, dropped;
static const char *phase = "probe";
static uint64_t t0;
static hw_mmio hw;

static void log_access(char op, uint32_t reg, const void *buf, size_t len)
{
    rec *r;
    if (nrec >= MAX_REC) { dropped++; return; }
    r = &recs[nrec++];
    r->phase = phase;
    r->t = hw_mmio_ops.now_us(&hw) - t0;
    r->op = op;
    r->reg = reg;
    r->len = len;
    memcpy(r->b, buf, len < sizeof r->b ? len : sizeof r->b);
}

static int rd(void *ctx, unsigned loc, uint32_t reg, void *buf, size_t len)
{
    int rc = hw_mmio_ops.read(ctx, loc, reg, buf, len);
    if (!rc) log_access('R', reg, buf, len);
    return rc;
}

static int wr(void *ctx, unsigned loc, uint32_t reg, const void *buf, size_t len)
{
    int rc = hw_mmio_ops.write(ctx, loc, reg, buf, len);
    if (!rc) log_access('W', reg, buf, len);
    return rc;
}

static uint64_t now(void *ctx) { return hw_mmio_ops.now_us(ctx); }
static void sleep_us(void *ctx, uint32_t us) { hw_mmio_ops.sleep_us(ctx, us); }

static const tis_ops traced = { rd, wr, now, sleep_us };

static const char *reg_name(uint32_t reg)
{
    switch (reg) {
    case TIS_ACCESS: return "ACCESS";
    case TIS_INT_ENABLE: return "INT_ENABLE";
    case TIS_INT_VECTOR: return "INT_VECTOR";
    case TIS_INT_STATUS: return "INT_STATUS";
    case TIS_INTF_CAPABILITY: return "INTF_CAPABILITY";
    case TIS_STS: return "STS";
    case TIS_DATA_FIFO: return "DATA_FIFO";
    case TIS_INTERFACE_ID: return "INTERFACE_ID";
    case TIS_DID_VID: return "DID_VID";
    case TIS_RID: return "RID";
    default: return "?";
    }
}

int main(int argc, char **argv)
{
    uint64_t phys = TIS_MMIO_BASE;
    tis_dev d;
    uint8_t cmd[64], rsp[256];
    size_t clen, rlen;
    unsigned i, k;
    int opt, rc;

    while ((opt = getopt(argc, argv, "a:")) != -1) {
        if (opt == 'a') phys = strtoull(optarg, NULL, 0);
        else { fprintf(stderr, "usage: %s [-a phys_addr]\n", argv[0]); return 2; }
    }
    if ((rc = hw_mmio_map(&hw, phys))) {
        fprintf(stderr, "tpm-regtrace: cannot map %#llx: %s\n", (unsigned long long)phys, strerror(rc));
        return 1;
    }
    t0 = hw_mmio_ops.now_us(&hw);
    if ((rc = tis_init(&d, &traced, &hw, 0))) {
        fprintf(stderr, "tpm-regtrace: %s\n", tis_strerror(rc));
        return 1;
    }

    phase = "startup";
    clen = cmd_startup_clear(cmd);
    rc = tis_transact(&d, cmd, clen, rsp, sizeof rsp, &rlen);
    printf("INFO startup %s rc %#x\n", rc ? tis_strerror(rc) : "ok", rc ? 0 : (unsigned)get32(rsp + 6));

    phase = "getrandom";
    clen = cmd_get_random(cmd, 16);
    rc = tis_transact(&d, cmd, clen, rsp, sizeof rsp, &rlen);
    printf("INFO getrandom %s rc %#x, %u response bytes\n", rc ? tis_strerror(rc) : "ok",
           rc ? 0 : (unsigned)get32(rsp + 6), rc ? 0 : (unsigned)rlen);
    tis_release_locality(&d);

    for (i = 0; i < nrec; i++) {
        rec *r = &recs[i];
        printf("REG %s %llu %c %s %u ", r->phase, (unsigned long long)r->t, r->op, reg_name(r->reg), (unsigned)r->len);
        if (r->reg == TIS_DATA_FIFO || r->len > 4) {
            for (k = 0; k < r->len && k < sizeof r->b; k++) printf("%02x", r->b[k]);
        } else {
            uint32_t v = 0;
            for (k = 0; k < r->len; k++) v |= (uint32_t)r->b[k] << (8 * k);
            printf("%#x", v);
        }
        printf("\n");
    }
    printf("INFO %u accesses recorded, %u dropped, vendor %04x device %04x\n", nrec, dropped,
           d.did_vid & 0xFFFF, d.did_vid >> 16);
    hw_mmio_unmap(&hw);
    return rc ? 1 : 0;
}
