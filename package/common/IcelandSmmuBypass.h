// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pass-through stream mapping in the firmware-managed apps SMMU (SM8850P: 128 pages + 81 banks = 0xd1000 within 0x100000).
// Identical bypass protocol to UniXNU-sheng/package/SmmuBypass.h: never touches global sCR0; shares last context bank
// (SCTLR=0, CBA2R.VA64=1, CBAR=0x10000) and writes S2CR before SMR with readback verification.
#ifndef ICELAND_SMMU_BYPASS_H
#define ICELAND_SMMU_BYPASS_H
#include <stdint.h>

struct smmu_io {
    void *ctx;
    uint32_t (*rd)(void *ctx, unsigned offset);
    void (*wr)(void *ctx, unsigned offset, uint32_t value);
};
struct smmu_plan {
    unsigned slot, bank, pages;
    int reuse;
    int bank_ready;
    const char *error;
};
static inline unsigned smmu_bits(unsigned code) {
    switch (code) {case 0: return 32; case 1: return 36; case 2: return 40; case 3: return 42; case 4: return 44; case 5: return 48; default: return 0;}
}
static inline struct smmu_plan smmu_plan_bypass_masked(const struct smmu_io *io, uint16_t stream, uint16_t mask, uint64_t dma, uint64_t bytes) {
    struct smmu_plan p = {0xffffffffu, 0, 0, 0, 0, 0};
    uint32_t idr0 = io->rd(io->ctx, 0x20), idr1 = io->rd(io->ctx, 0x24), idr2 = io->rd(io->ctx, 0x28);
    unsigned count = idr0 & 255;
    if (!(idr0 & (1u << 30)) || !(idr2 & (1u << 12))) {p.error = "SMMU AArch64 stage 1 unsupported"; return p;}
    for (unsigned shift = 0; shift <= 8; shift += 4) {
        unsigned bits = smmu_bits((idr2 >> shift) & 15);
        if (!bits || !bytes || dma >= (1ull << bits) || bytes > (1ull << bits) - dma) {p.error = "DMA exceeds SMMU address width"; return p;}
    }
    unsigned banks = idr1 & 255;
    p.pages = 1u << (((idr1 >> 28) & 7) + 1);
    if ((idr1 >> 31) || !count || p.pages > 128 || banks < 2 || banks > 128 || (p.pages + banks) * 4096u > 0x100000u) {
        p.error = "unsupported SMMU geometry"; return p;
    }
    if (count > 128) count = 128;
    p.bank = banks - 1;
    stream &= 0x7fffu;
    mask &= 0x7fffu;
    unsigned matches = 0, sharing = 0;
    for (unsigned i = 0; i < count; ++i) {
        uint32_t smr = io->rd(io->ctx, 0x800 + 4 * i);
        if (!(smr & 0x80000000u)) {if (p.slot == 0xffffffffu) p.slot = i; continue;}
        uint32_t s2cr = io->rd(io->ctx, 0xc00 + 4 * i);
        uint32_t emask = (smr >> 16) & 0x7fffu;
        int ourBank = ((s2cr >> 16) & 3) == 0 && (s2cr & 255) == p.bank;
        if ((((smr ^ stream) & 0x7fffu) & ~(emask | mask)) == 0) {
            if (++matches > 1 || emask != mask || (smr & 0x7fffu) != stream || !ourBank) {
                p.slot = i; p.error = "conflicting stream mapping"; return p;
            }
            p.reuse = 1; p.slot = i;
        } else if (ourBank) {
            ++sharing;
        }
    }
    uint32_t sctlr = io->rd(io->ctx, (p.pages + p.bank) * 4096u);
    uint32_t cbar = io->rd(io->ctx, 0x1000 + 4 * p.bank), cba2r = io->rd(io->ctx, 0x1800 + 4 * p.bank);
    p.bank_ready = (sctlr == 0 && cbar == 0x10000 && (cba2r & ~1u) == 0 && (cba2r & 1u));
    if ((sctlr & 1) || ((sharing || p.reuse) && !p.bank_ready)) {p.error = "reserved context bank is not a bypass bank"; return p;}
    if (p.slot == 0xffffffffu) p.error = "no free stream-match group";
    return p;
}
static inline struct smmu_plan smmu_plan_bypass(const struct smmu_io *io, uint16_t stream, uint64_t dma, uint64_t bytes) {
    return smmu_plan_bypass_masked(io, stream, 0u, dma, bytes);
}
static inline const char *smmu_configure_bypass_masked(const struct smmu_io *io, const struct smmu_plan *p, uint16_t stream, uint16_t mask) {
    if (p->error) return p->error;
    unsigned cb = (p->pages + p->bank) * 4096u;
    if (!p->bank_ready) {
        io->wr(io->ctx, cb, 0);
        io->wr(io->ctx, 0x1800 + 4 * p->bank, 1);
        io->wr(io->ctx, 0x1000 + 4 * p->bank, 0x10000);
    }
    if (io->rd(io->ctx, cb) != 0 || io->rd(io->ctx, 0x1800 + 4 * p->bank) != 1 || io->rd(io->ctx, 0x1000 + 4 * p->bank) != 0x10000)
        return "SMMU bypass bank readback";
    const uint32_t smrVal = 0x80000000u | ((uint32_t)(mask & 0x7fffu) << 16) | (uint32_t)(stream & 0x7fffu);
    if (!p->reuse) {
        io->wr(io->ctx, 0xc00 + 4 * p->slot, p->bank);
        if (io->rd(io->ctx, 0xc00 + 4 * p->slot) != p->bank) return "SMMU stream context readback";
        io->wr(io->ctx, 0x800 + 4 * p->slot, smrVal);
    }
    if (io->rd(io->ctx, 0x800 + 4 * p->slot) != smrVal || io->rd(io->ctx, 0xc00 + 4 * p->slot) != p->bank)
        return "SMMU stream mapping readback";
    return 0;
}
static inline const char *smmu_configure_bypass(const struct smmu_io *io, const struct smmu_plan *p, uint16_t stream) {
    return smmu_configure_bypass_masked(io, p, stream, 0u);
}
static inline void smmu_teardown_bypass(const struct smmu_io *io, const struct smmu_plan *p) {
    if (!io || !p || p->error || p->reuse || p->slot == 0xffffffffu) return;
    io->wr(io->ctx, 0x800 + 4 * p->slot, 0u);
    io->wr(io->ctx, 0xc00 + 4 * p->slot, 0u);
}
#endif
