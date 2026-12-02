// SPDX-License-Identifier: BSD-2-Clause-Patent
// OnePlus Pad 3 Pro (OPD2513 / SM8850P / kaanapali) NT36536 touch controller board facts.
// All addresses verified from OPD2513 live devicetree + mainline Linux gcc-kaanapali.c & pinctrl-kaanapali.c.
#ifndef ICELAND_TOUCH_BOARD_H
#define ICELAND_TOUCH_BOARD_H
#include <stdint.h>

// OPD2513 DT: qcom,qupv3_4_geni_se@1ac0000 -> spi@1a80000 (size 0x4000), SPI IRQ 0x358 (INTID 888).
#define TB_QUP_WRAPPER_BASE 0x01ac0000ULL
#define TB_SE_BASE          0x01a80000ULL
#define TB_SE_SIZE          0x4000ULL
#define TB_SE_IRQ_INTID     (32u + 0x358u)

// gcc-kaanapali.c (Linux mainline): GCC at 0x100000, QUPv3 wrap4 votes in APCS vote reg 0x52018.
#define TB_GCC_BASE         0x00100000ULL
#define TB_GCC_VOTE_ENABLE  0x52018u
#define TB_VOTE_WRAP4_M_AHB   (1u << 22)  // halt 0x23548
#define TB_VOTE_WRAP4_S_AHB   (1u << 23)  // halt 0x2354c
#define TB_VOTE_WRAP4_CORE    (1u << 24)  // halt 0x23550
#define TB_VOTE_WRAP4_CORE_2X (1u << 25)  // halt 0x23564
#define TB_VOTE_WRAP4_S0      (1u << 26)  // halt 0xa9004
#define TB_VOTE_ALL (TB_VOTE_WRAP4_M_AHB | TB_VOTE_WRAP4_S_AHB | TB_VOTE_WRAP4_CORE | TB_VOTE_WRAP4_CORE_2X | TB_VOTE_WRAP4_S0)

#define TB_HALT_M_AHB       0x23548u
#define TB_HALT_S_AHB       0x2354cu
#define TB_HALT_CORE        0x23550u
#define TB_HALT_CORE_2X     0x23564u
#define TB_HALT_S0          0xa9004u
#define TB_CBCR_CLK_OFF     (1u << 31)

// gcc_qupv3_wrap4_s0_clk_src: cmd_rcgr 0xa9014 (DFS-managed SE RCG).
#define TB_S0_RCG           0xa9014u
#define TB_RCG_CMD          0x0u
#define TB_RCG_CFG          0x4u
#define TB_RCG_DFSR_CMD     0x14u
#define TB_RCG_PERF_CFG(l)  (0x1cu + 4u * (l))
#define TB_RCG_PERF_M(l)    (0x5cu + 4u * (l))
#define TB_RCG_PERF_N(l)    (0x9cu + 4u * (l))
#define TB_DFS_LEVELS       8u

// SM8850P (kaanapali.dtsi) APSS TLMM GPIO bank at 0x0f100000 (stride 0x1000 per GPIO; 0x0f000000..0x0f0fffff is TZ/XPU!).
#define TB_TLMM_BASE        0x0f100000ULL
#define TB_GPIO_STRIDE      0x1000u
#define TB_GPIO_SPI_MISO    48u
#define TB_GPIO_SPI_MOSI    49u
#define TB_GPIO_SPI_CLK     50u
#define TB_GPIO_SPI_CS      51u
#define TB_GPIO_IRQ         158u
#define TB_FUNC_QUP4_SE0    1u
#define TB_DRIVE_6MA        2u

#define TB_SPI_MODE         0u
#define TB_SPI_DEFAULT_HZ   12000000u
#define TB_SPI_MAX_HZ       12000000u

// OPD2513 NT36536 panel logical dimensions (10x sub-pixel resolution reported in coord packets).
#define TB_PANEL_X_MAX      24000u
#define TB_PANEL_Y_MAX      33920u

static inline uint32_t tb_pin_cfg(unsigned func, unsigned drive_code) {
    return ((func & 15u) << 2) | ((drive_code & 7u) << 6);
}
static inline uint32_t tb_tlmm_ctl(unsigned gpio) { return gpio * TB_GPIO_STRIDE; }
static inline uint32_t tb_tlmm_io(unsigned gpio)  { return gpio * TB_GPIO_STRIDE + 4u; }

static inline uint64_t tb_src_hz(unsigned sel) {
    return sel == 0 ? 19200000ULL : sel == 1 ? 600000000ULL : sel == 6 ? 300000000ULL : 0ULL;
}
static inline uint64_t tb_calc_rate(uint64_t prate, uint32_t m, uint32_t n, unsigned mode, unsigned hid) {
    if (hid) { prate *= 2; prate /= hid + 1; }
    if (mode && n) { prate *= m; prate /= n; }
    return prate;
}
static inline uint64_t tb_dfs_level_hz(uint32_t cfg, uint32_t mreg, uint32_t nreg) {
    unsigned src = (cfg >> 8) & 7u, mode = (cfg >> 12) & 3u, hid = cfg & 0x1fu;
    uint32_t m = 0, n = 0;
    if (mode) { m = mreg & 0xffffu; n = ((~nreg) & 0xffffu) + m; }
    return tb_calc_rate(tb_src_hz(src), m, n, mode, hid);
}
struct tb_clock_choice { unsigned level, div; uint64_t sclk_hz, actual_hz; };
static inline int tb_choose_clock(const uint64_t *level_hz, unsigned n, unsigned os, unsigned target, struct tb_clock_choice *out) {
    int found = 0;
    for (unsigned l = 0; l < n; ++l) {
        uint64_t f = level_hz[l];
        if (!f) continue;
        uint64_t d = (f + (uint64_t)os * target - 1) / ((uint64_t)os * target);
        if (d < 1) d = 1;
        if (d > 0xfff) continue;
        uint64_t actual = f / (os * d);
        if (actual > target) continue;
        if (!found || actual > out->actual_hz || (actual == out->actual_hz && d < out->div)) {
            out->level = l; out->div = (unsigned)d; out->sclk_hz = f; out->actual_hz = actual; found = 1;
        }
    }
    return found ? 0 : -1;
}
#endif
