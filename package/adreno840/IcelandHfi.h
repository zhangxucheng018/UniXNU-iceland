// SPDX-License-Identifier: BSD-2-Clause-Patent
// HFI startup tables for OPD2513's Adreno 840 GMU (verified against live.dts qcom,gpu-pwrlevels-1,
// qcom,gmu-freq-table, qcom,bus-table-ddr).
#ifndef ICELAND_HFI_H
#define ICELAND_HFI_H
#include <stdint.h>
#include "IcelandCmdDb.h"
#ifdef __cplusplus
extern "C" {
#endif
#define IHF_MSG_BW_TABLE 3
#define IHF_MSG_START 10
#define IHF_MSG_CORE_FW_START 14
#define IHF_MSG_TABLE 15
#define IHF_MSG_GX_BW_PERF_VOTE 30
#define IHF_TABLE_GPU_PERF 1
#define IHF_GPU_LEVELS 19
#define IHF_GMU_LEVELS 3
#define IHF_BWS 12
#define IHF_BCMS 3
#define IHF_PERF_WORDS (6 + 3 * IHF_GPU_LEVELS + 2 * IHF_GMU_LEVELS)
#define IHF_BW_WORDS 159
#define IHF_BCM_CMD(commit, valid, x, y) \
    (((uint32_t)(commit) << 30) | ((uint32_t)(valid) << 29) | (((uint32_t)(x) & 0x3fff) << 14) | ((uint32_t)(y) & 0x3fff))

struct ihf_level {uint32_t khz; uint16_t level; uint16_t bw;};
extern const struct ihf_level ihf_gpu_levels[IHF_GPU_LEVELS];
extern const struct ihf_level ihf_gmu_levels[IHF_GMU_LEVELS];
extern const uint32_t ihf_bw_kbps[IHF_BWS];

enum {IHF_OK = 0, IHF_DB, IHF_GFX_LEVEL, IHF_GX_SECONDARY, IHF_MX_LEVEL, IHF_CX_LEVEL, IHF_CX_SECONDARY, IHF_BCM_AUX};
struct ihf_tables {
    int status, failed_level;
    uint32_t gx[IHF_GPU_LEVELS], dep[IHF_GPU_LEVELS], cx[IHF_GMU_LEVELS];
    uint32_t bcm_unit[IHF_BCMS], bcm_width[IHF_BCMS], bcm_vcd[IHF_BCMS];
    uint32_t ib[IHF_BWS][IHF_BCMS];
    uint32_t perf[IHF_PERF_WORDS];
    uint32_t bw[IHF_BW_WORDS];
    uint32_t perf_index, bw_index;
};
int ihf_build(const struct icd_result *db, struct ihf_tables *t);
#ifdef __cplusplus
}
#endif
#endif
