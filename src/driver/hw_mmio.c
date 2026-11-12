/*
 * QNX hardware access for the TIS core: the TPM's registers mapped from
 * physical memory (0xFED40000 on PCs and in QEMU's tpm-tis device).
 */
#include "hw_mmio.h"
#include "tis_regs.h"

#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

static volatile uint8_t *reg8(hw_mmio *h, unsigned loc, uint32_t reg)
{
    return h->base + loc * TIS_LOCALITY_STRIDE + reg;
}

static int mmio_read(void *ctx, unsigned loc, uint32_t reg, void *buf, size_t len)
{
    hw_mmio *h = ctx;
    uint8_t *out = buf;
    size_t i;

    if (loc > TIS_MAX_LOCALITY)
        return -1;
    if (reg == TIS_DATA_FIFO) {           /* same byte register, again and again */
        volatile uint8_t *fifo = reg8(h, loc, reg);
        for (i = 0; i < len; i++)
            out[i] = *fifo;
        return 0;
    }
    if (len == 4 && (reg & 3) == 0) {     /* one 32-bit access, as the spec wants */
        uint32_t v = *(volatile uint32_t *)(void *)reg8(h, loc, reg);
        out[0] = (uint8_t)v; out[1] = (uint8_t)(v >> 8);
        out[2] = (uint8_t)(v >> 16); out[3] = (uint8_t)(v >> 24);
        return 0;
    }
    for (i = 0; i < len; i++)
        out[i] = *reg8(h, loc, reg + (uint32_t)i);
    return 0;
}

static int mmio_write(void *ctx, unsigned loc, uint32_t reg, const void *buf, size_t len)
{
    hw_mmio *h = ctx;
    const uint8_t *in = buf;
    size_t i;

    if (loc > TIS_MAX_LOCALITY)
        return -1;
    if (reg == TIS_DATA_FIFO) {
        volatile uint8_t *fifo = reg8(h, loc, reg);
        for (i = 0; i < len; i++)
            *fifo = in[i];
        return 0;
    }
    if (len == 4 && (reg & 3) == 0) {
        uint32_t v = (uint32_t)in[0] | ((uint32_t)in[1] << 8) | ((uint32_t)in[2] << 16) | ((uint32_t)in[3] << 24);
        *(volatile uint32_t *)(void *)reg8(h, loc, reg) = v;
        return 0;
    }
    for (i = 0; i < len; i++)
        *reg8(h, loc, reg + (uint32_t)i) = in[i];
    return 0;
}

static uint64_t mmio_now(void *ctx)
{
    struct timespec ts;
    (void)ctx;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static void mmio_sleep(void *ctx, uint32_t us)
{
    (void)ctx;
    if (us < 1000) {
        /* Shorter than a clock tick: a timed sleep would round up to a whole
         * tick, so spin briefly instead. The core only does this for the
         * first 2 ms of any wait. */
        nanospin_ns((unsigned long)us * 1000u);
    } else {
        struct timespec ts = { 0, (long)us * 1000L };
        nanosleep(&ts, NULL);
    }
}

const tis_ops hw_mmio_ops = { mmio_read, mmio_write, mmio_now, mmio_sleep };

int hw_mmio_map(hw_mmio *h, uint64_t phys)
{
    void *p = mmap_device_memory(NULL, TIS_MMIO_SIZE, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, phys);
    if (p == MAP_FAILED)
        return errno;
    h->base = p;
    h->phys = phys;
    return 0;
}

void hw_mmio_unmap(hw_mmio *h)
{
    if (h->base)
        munmap_device_memory((void *)h->base, TIS_MMIO_SIZE);
    h->base = NULL;
}
