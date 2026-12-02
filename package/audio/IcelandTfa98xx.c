/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* NXP TFA98xx-v6 6-speaker smart PA driver for OnePlus Pad 3 Pro (OPD2513). */
#include "IcelandTfa98xx.h"
#include <string.h>

/* Verified from OPD2513 live devicetree (i2c@a80000 & i2c@1a8c000): */
const IcelandTfaDesc iceland_tfa_amps[ICELAND_TFA_AMPS] = {
    { 0u, 0x34u, 160u, 0x01u, 0u },
    { 0u, 0x36u, 116u, 0x04u, 1u },
    { 0u, 0x37u, 117u, 0x10u, 2u },
    { 1u, 0x34u,   2u, 0x02u, 3u },
    { 1u, 0x36u, 114u, 0x08u, 4u },
    { 1u, 0x37u, 115u, 0x20u, 5u },
};

int iceland_tfa_probe_all(const IcelandTfaIo *io, IcelandTfaState out[ICELAND_TFA_AMPS], uint32_t *present_mask) {
    uint32_t mask = 0;
    if (!io || !io->reg_read16 || !out) return -1;
    memset(out, 0, sizeof(IcelandTfaState) * ICELAND_TFA_AMPS);
    for (unsigned i = 0; i < ICELAND_TFA_AMPS; ++i) {
        const IcelandTfaDesc *d = &iceland_tfa_amps[i];
        uint16_t rev = 0, st = 0;
        if (io->reg_read16(io->ctx, d->bus, d->addr, TFA_REG_REV, &rev) == 0 && rev != 0u && rev != 0xffffu) {
            io->reg_read16(io->ctx, d->bus, d->addr, TFA_REG_STATUS, &st);
            out[i].rev = rev;
            out[i].status = st;
            out[i].present = 1u;
            mask |= (1u << i);
        }
    }
    if (present_mask) *present_mask = mask;
    return mask ? 0 : -1;
}

int iceland_tfa_power(const IcelandTfaIo *io, IcelandTfaState states[ICELAND_TFA_AMPS], int enable) {
    if (!io || !io->reg_read16 || !io->reg_write16 || !states) return -1;
    int ok = 0;
    for (unsigned i = 0; i < ICELAND_TFA_AMPS; ++i) {
        if (!states[i].present) continue;
        const IcelandTfaDesc *d = &iceland_tfa_amps[i];
        uint16_t sys = 0;
        if (io->reg_read16(io->ctx, d->bus, d->addr, TFA_REG_SYS_CTRL, &sys) != 0) continue;
        if (enable) {
            /* Configure 48 kHz TDM/I2S input and bring out of power-down with amp enabled. */
            uint16_t next = (uint16_t)((sys & ~TFA_SYS_PWDN) | TFA_SYS_AMPE | TFA_SYS_SBSL | TFA_SYS_MANSCONF);
            if (io->reg_write16(io->ctx, d->bus, d->addr, TFA_REG_SYS_CTRL, next) == 0) {
                states[i].powered = 1u;
                ++ok;
            }
        } else {
            uint16_t next = (uint16_t)((sys & ~TFA_SYS_AMPE) | TFA_SYS_PWDN);
            if (io->reg_write16(io->ctx, d->bus, d->addr, TFA_REG_SYS_CTRL, next) == 0) {
                states[i].powered = 0u;
                ++ok;
            }
        }
    }
    if (io->sleep_ms) io->sleep_ms(io->ctx, enable ? 10u : 2u);
    for (unsigned i = 0; i < ICELAND_TFA_AMPS; ++i) {
        if (!states[i].present) continue;
        const IcelandTfaDesc *d = &iceland_tfa_amps[i];
        io->reg_read16(io->ctx, d->bus, d->addr, TFA_REG_STATUS, &states[i].status);
    }
    return ok > 0 ? 0 : -1;
}
