// SPDX-License-Identifier: BSD-2-Clause-Patent
// Cold start of OPD2513's Adreno 840 GMU (gen8_2_1, gmu_chipid 0x08020100, gen80200_gmu.bin).
#ifndef ICELAND_GMU_H
#define ICELAND_GMU_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

enum {IGM_WIN_GMU = 0, IGM_WIN_RSCC = 1, IGM_WIN_GPU = 2, IGM_WIN_CXMISC = 3, IGM_WINDOWS = 4};
#define IGM_GMU_BASE 0x03d37000ULL
#define IGM_GMU_SIZE 0x68000ULL
#define IGM_RSCC_BASE 0x03d50000ULL
#define IGM_RSCC_SIZE 0x10000ULL
#define IGM_GPU_BASE 0x03d00000ULL
#define IGM_GPU_SIZE 0x40000ULL
#define IGM_CXMISC_BASE 0x03d9e000ULL
#define IGM_CXMISC_SIZE 0x2000ULL
#define IGM_GMU(dword) ((uint32_t)((dword) * 4u - 0x37000u))

#define IGM_CM3_ITCM_START 0x1b400
#define IGM_CM3_DTCM_START 0x1c400
#define IGM_ICACHE_CONFIG 0x1f400
#define IGM_DCACHE_CONFIG 0x1f401
#define IGM_SYS_BUS_CONFIG 0x1f40f
#define IGM_MRC_GBIF_QOS_CTRL 0x1f50b
#define IGM_PWR_CLK_STATUS 0x1f7e8
#define IGM_CX_FAL_INTF 0x1f7ec
#define IGM_CX_FALNEXT_INTF 0x1f7ed
#define IGM_CM3_SYSRESET 0x1f800
#define IGM_CM3_BOOT_CONFIG 0x1f801
#define IGM_CM3_FW_INIT_RESULT 0x1f81c
#define IGM_CM3_CFG 0x1f82d
#define IGM_HFI_CTRL_STATUS 0x1f980
#define IGM_HFI_QTBL_INFO 0x1f984
#define IGM_HFI_QTBL_ADDR 0x1f985
#define IGM_HFI_CTRL_INIT 0x1f986
#define IGM_GMU2HOST_INTR_CLR 0x1f991
#define IGM_GMU2HOST_INTR_INFO 0x1f992
#define IGM_GMU2HOST_INTR_MASK 0x1f993
#define IGM_HOST2GMU_INTR_SET 0x1f994
#define IGM_GENERAL_8 0x1f9c8
#define IGM_GENERAL_9 0x1f9c9
#define IGM_GENERAL_10 0x1f9ca
#define IGM_AO_HOST_INTERRUPT_CLR 0x23b04
#define IGM_AO_HOST_INTERRUPT_STATUS 0x23b05
#define IGM_AO_HOST_INTERRUPT_MASK 0x23b06
#define IGM_RSCC_CONTROL_ACK 0x23b08
#define IGM_AHB_FENCE_RANGE_0 0x23b11
#define IGM_AO_GPU_CX_BUSY_MASK 0x23b0e
#define IGM_POWER_COUNTER_ENABLE 0x1fc10
#define IGM_POWER_COUNTER_SELECT_XO0 0x1fc40
#define IGM_POWER_COUNTER_XO0_L 0x1fca0
#define IGM_POWER_COUNTER_XO0_H 0x1fca1
#define IGM_GBIF_CX_CONFIG (0x3c00 * 4)
#define IGM_GBIF_QSB_SIDE(n) ((0x3c03 + (n)) * 4)
#define IGM_RSC_STATUS0 (0x004 * 4)
#define IGM_RSCC_SEQ_BUSY (0x101 * 4)
#define IGM_CX_TCM_RET_CNTL (0x39 * 4)

#define IGM_GMU_CHIPID 0x08020100u
#define IGM_FENCE_RANGE (0x80000000u | (0x32u << 18) | 0x8c0u)
#define IGM_GBIF_QSB 0x00071e20u
#define IGM_GBIF_CX 0x20023000u
#define IGM_GMU_AO_FATAL 0x29u
#define IGM_CM3_FAULT (1u << 23)
#define IGM_DTCM_BASE 0x10004000u
#define IGM_TCM_BYTES 0x4000u

struct igm_io {
    void *cookie;
    int (*read32)(void *cookie, unsigned window, uint32_t offset, uint32_t *out);
    int (*write32)(void *cookie, unsigned window, uint32_t offset, uint32_t value);
    void (*barrier)(void *cookie);
    void (*delay_us)(void *cookie, unsigned us);
};
struct igm_memory {volatile uint32_t *cpu; uint32_t bytes, iova;};
struct igm_config {
    const uint8_t *firmware;
    size_t firmware_bytes;
    struct igm_memory icache, dummy, debug, log, hfi;
    int (*hfi_init)(void *cookie, volatile uint32_t *shared, uint32_t bytes, uint32_t iova);
    void *hfi_cookie;
};

enum {IGM_DEST_ITCM = 1, IGM_DEST_DTCM = 2, IGM_DEST_ICACHE = 3, IGM_DEST_DUMMY = 4};
struct igm_block {uint32_t address, bytes, payload_offset, dest;};
#define IGM_MAX_BLOCKS 16
int igm_plan(const uint8_t *firmware, size_t bytes, const struct igm_config *c, struct igm_block *blocks, unsigned capacity,
             unsigned *count, unsigned *small);

enum igm_status {IGM_OK = 0, IGM_ARGUMENT, IGM_FIRMWARE, IGM_NOT_IN_RESET, IGM_STALE_HFI, IGM_IO, IGM_READBACK, IGM_HFI_INIT,
                 IGM_FAULT, IGM_FW_TIMEOUT, IGM_HFI_TIMEOUT};
struct igm_result {
    unsigned phase;
    enum igm_status status;
    unsigned blocks, small, itcm_bytes, dtcm_bytes, memory_bytes;
    uint32_t sysreset, hfi_before, tcm_ret, rsc_status, seq_busy, rscc_ack;
    uint32_t version, mask, ready;
    uint32_t fw_init, hfi_status, ao_status, gmu2host, pwr_clk;
    unsigned fw_polls, hfi_polls;
    uint32_t mismatch_dword, mismatch_got, mismatch_want;
};
enum igm_status igm_cold_start(const struct igm_io *io, const struct igm_config *c, struct igm_result *r);

#ifdef __cplusplus
}
#endif
#endif
