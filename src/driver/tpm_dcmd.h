/*
 * devctl() commands understood by /dev/tpm0 (shared by the driver and tools).
 */
#ifndef TPM_DCMD_H
#define TPM_DCMD_H

#include <stdint.h>
#include <devctl.h>

typedef struct tpm_drv_info {
    uint32_t did_vid;       /* TPM_DID_VID register: device id << 16 | vendor id */
    uint8_t  rid;           /* revision id */
    uint8_t  locality;
    uint8_t  iftype;        /* 0 = FIFO (PTP), 0xF = TIS 1.3 */
    uint8_t  reserved;
    uint64_t phys;          /* register base address */
    uint64_t commands;      /* completed commands */
    uint64_t errors;        /* failed transactions */
    uint64_t timeouts;
    uint64_t retries;       /* responses re-read after a protocol error */
    uint64_t cancels;
    uint64_t busy_us_total; /* time spent inside commands */
    uint32_t busy_us_max;   /* slowest single command */
    uint32_t last_us;       /* most recent command */
} tpm_drv_info;

#define DCMD_TPM_GET_INFO   __DIOF(_DCMD_MISC, 0x54, tpm_drv_info)
#define DCMD_TPM_CANCEL     __DION(_DCMD_MISC, 0x55)

#endif
