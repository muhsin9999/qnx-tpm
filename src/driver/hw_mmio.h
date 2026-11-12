#ifndef HW_MMIO_H
#define HW_MMIO_H

#include <stdint.h>
#include "tis.h"

typedef struct hw_mmio {
    volatile uint8_t *base;
    uint64_t phys;
} hw_mmio;

int hw_mmio_map(hw_mmio *h, uint64_t phys);   /* returns 0 or an errno */
void hw_mmio_unmap(hw_mmio *h);

extern const tis_ops hw_mmio_ops;

#endif
