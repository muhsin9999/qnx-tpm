/*
 * TPM register map for the FIFO interface ("TIS"), from the TCG PC Client
 * Platform TPM Profile (PTP) Specification for TPM 2.0, section 6.
 *
 * Each of the five localities has its own 4 KiB copy of these registers.
 * On a PC (and in QEMU's tpm-tis device) they are memory mapped at
 * 0xFED40000 + locality * 0x1000.
 */
#ifndef TIS_REGS_H
#define TIS_REGS_H

#define TIS_MMIO_BASE        0xFED40000u
#define TIS_LOCALITY_STRIDE  0x1000u
#define TIS_MMIO_SIZE        (5u * TIS_LOCALITY_STRIDE)
#define TIS_MAX_LOCALITY     4u

/* Register offsets inside one locality. */
#define TIS_ACCESS           0x00u  /* 8 bit  */
#define TIS_INT_ENABLE       0x08u  /* 32 bit */
#define TIS_INT_VECTOR       0x0Cu  /* 8 bit  */
#define TIS_INT_STATUS       0x10u  /* 32 bit */
#define TIS_INTF_CAPABILITY  0x14u  /* 32 bit */
#define TIS_STS              0x18u  /* 32 bit: status, burstCount, family */
#define TIS_DATA_FIFO        0x24u  /* 8 bit window, read or write */
#define TIS_INTERFACE_ID     0x30u  /* 32 bit */
#define TIS_DID_VID          0xF00u /* 32 bit: device id << 16 | vendor id */
#define TIS_RID              0xF04u /* 8 bit  */

/* TPM_ACCESS bits */
#define TIS_ACCESS_VALID          0x80u /* tpmRegValidSts */
#define TIS_ACCESS_ACTIVE         0x20u /* activeLocality (write 1 to give it up) */
#define TIS_ACCESS_SEIZED         0x10u /* beenSeized */
#define TIS_ACCESS_SEIZE          0x08u
#define TIS_ACCESS_PENDING        0x04u /* pendingRequest */
#define TIS_ACCESS_REQUEST_USE    0x02u
#define TIS_ACCESS_ESTABLISHMENT  0x01u

/* TPM_STS bits (low byte) */
#define TIS_STS_VALID             0x80u
#define TIS_STS_COMMAND_READY     0x40u
#define TIS_STS_GO                0x20u
#define TIS_STS_DATA_AVAIL        0x10u
#define TIS_STS_EXPECT            0x08u
#define TIS_STS_SELFTEST_DONE     0x04u
#define TIS_STS_RESPONSE_RETRY    0x02u
/* TPM_STS bits (upper bytes) */
#define TIS_STS_BURST_SHIFT       8
#define TIS_STS_BURST_MASK        0xFFFFu
#define TIS_STS_COMMAND_CANCEL    (1u << 24)
#define TIS_STS_RESET_ESTABLISH   (1u << 25)
#define TIS_STS_FAMILY_SHIFT      26
#define TIS_STS_FAMILY_MASK       0x3u
#define TIS_STS_FAMILY_TPM2       0x1u

/* TPM_INTERFACE_ID, InterfaceType (bits 3:0) */
#define TIS_IFTYPE_FIFO_PTP       0x0u
#define TIS_IFTYPE_CRB            0x1u
#define TIS_IFTYPE_TIS13          0xFu

/* Timeouts from PTP spec table 17 (milliseconds). */
#define TIS_TIMEOUT_A_MS   750u   /* locality, burstCount */
#define TIS_TIMEOUT_B_MS   2000u  /* commandReady */
#define TIS_TIMEOUT_C_MS   200u   /* stsValid */
#define TIS_TIMEOUT_D_MS   30u

#endif
