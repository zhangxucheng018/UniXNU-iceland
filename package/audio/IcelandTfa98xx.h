/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* NXP TFA98xx-v6 (6-speaker array on OnePlus Pad 3 Pro / OPD2513) I2C amplifier driver. */
#ifndef ICELAND_TFA98XX_H
#define ICELAND_TFA98XX_H
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ICELAND_TFA_AMPS 6u

typedef struct {
    int (*reg_read16)(void *ctx, uint8_t bus, uint8_t addr, uint8_t reg, uint16_t *out);
    int (*reg_write16)(void *ctx, uint8_t bus, uint8_t addr, uint8_t reg, uint16_t val);
    void (*sleep_ms)(void *ctx, uint32_t ms);
    void *ctx;
} IcelandTfaIo;

typedef struct {
    uint8_t bus;          /* 0 = i2c@a80000 (QUP1 SE0), 1 = i2c@1a8c000 (QUP4 SE3) */
    uint8_t addr;         /* 0x34, 0x36, 0x37 */
    uint8_t rst_gpio;     /* TLMM reset GPIO (active-low polarity=0 -> drive high to release) */
    uint8_t chan_cfg;     /* DT channel-config bitmask */
    uint8_t tdm_slot;     /* TDM slot index 0..5 */
} IcelandTfaDesc;

extern const IcelandTfaDesc iceland_tfa_amps[ICELAND_TFA_AMPS];

/* Standard TFA98xx 16-bit big-endian registers */
#define TFA_REG_STATUS      0x00u
#define TFA_REG_REV         0x03u
#define TFA_REG_I2SREG      0x04u
#define TFA_REG_AUDIO_CTR   0x06u
#define TFA_REG_SYS_CTRL    0x09u
#define TFA_REG_TDM_CONFIG0 0x10u
#define TFA_REG_TDM_CONFIG1 0x11u

/* SYS_CTRL (0x09) bits */
#define TFA_SYS_PWDN        (1u << 0)
#define TFA_SYS_I2CR        (1u << 1)
#define TFA_SYS_CFE         (1u << 2)
#define TFA_SYS_AMPE        (1u << 3)
#define TFA_SYS_DCA         (1u << 4)
#define TFA_SYS_SBSL        (1u << 5)
#define TFA_SYS_AMPC        (1u << 6)
#define TFA_SYS_MANSCONF    (1u << 9)

typedef struct {
    uint16_t rev;
    uint16_t status;
    uint8_t  present;
    uint8_t  powered;
} IcelandTfaState;

int iceland_tfa_probe_all(const IcelandTfaIo *io, IcelandTfaState out[ICELAND_TFA_AMPS], uint32_t *present_mask);
int iceland_tfa_power(const IcelandTfaIo *io, IcelandTfaState states[ICELAND_TFA_AMPS], int enable);

#ifdef __cplusplus
}
#endif
#endif
