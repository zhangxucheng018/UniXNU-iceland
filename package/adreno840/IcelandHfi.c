// SPDX-License-Identifier: BSD-2-Clause-Patent
// HFI startup tables for OPD2513's Adreno 840 GMU.
#include "IcelandHfi.h"

const struct ihf_level ihf_gpu_levels[IHF_GPU_LEVELS] = {
    {0, 0, 0}, {160000, 0x32, 1}, {191000, 0x33, 2}, {222000, 0x34, 2}, {282000, 0x36, 2}, {342000, 0x38, 2}, {382000, 0x3c, 2},
    {422000, 0x40, 3}, {461000, 0x4c, 3}, {500000, 0x50, 3}, {539000, 0x60, 3}, {578000, 0x80, 3}, {646000, 0x90, 5},
    {726000, 0xc0, 5}, {826000, 0xe0, 7}, {902000, 0x100, 7}, {967000, 0x140, 7}, {1050000, 0x1a0, 9}, {1200000, 0x1c0, 11},
};
const struct ihf_level ihf_gmu_levels[IHF_GMU_LEVELS] = {{0, 0, 0}, {475000, 0x38, 0}, {700000, 0x80, 0}};
const uint32_t ihf_bw_kbps[IHF_BWS] = {
    0x0, 0x209a8e, 0x50a524, 0x5caf6a, 0x65ce03, 0x7cb163, 0xa3140c, 0xbdf5c2, 0xdbb3e5, 0xfbc520, 0x11ce903, 0x13ddf1f
};

static uint16_t u16(const uint8_t *p) {return (uint16_t)(p[0] | (uint16_t)p[1] << 8);}
static uint32_t u32(const uint8_t *p) {return u16(p) | (uint32_t)u16(p + 2) << 16;}

static int arc_votes(const struct icd_resource *pri, const struct icd_resource *sec, const struct ihf_level *levels, unsigned n,
                     uint32_t *votes, int *failed) {
    unsigned pn = pri->aux_bytes / 2, sn = sec->aux_bytes / 2;
    if (!pri->aux || !sec->aux || !pn || !sn) return -1;
    for (unsigned i = 0; i < n; ++i) {
        unsigned level = levels[i].level, pindex = 0, sindex = 0, j;
        for (j = 0; j < pn; ++j) if (u16(pri->aux + 2 * j) >= level) {pindex = j; break;}
        if (j == pn) {*failed = (int)level; return -2;}
        for (j = 0; j < sn; ++j) {
            uint16_t s = u16(sec->aux + 2 * j);
            if (s >= level) {sindex = j; break;}
            if (s) sindex = j;
        }
        votes[i] = (uint32_t)u16(pri->aux + 2 * pindex) << 16 | sindex << 8 | pindex;
    }
    return 0;
}

int ihf_build(const struct icd_result *db, struct ihf_tables *t) {
    __builtin_memset(t, 0, sizeof *t);
    const unsigned need = (1u << ICD_GFX) | (1u << ICD_MX) | (1u << ICD_CX) | (1u << ICD_SH0) | (1u << ICD_MC0) | (1u << ICD_ACV) |
                          (1u << ICD_CN0);
    if (!db || db->status || (db->found & need) != need) return t->status = IHF_DB;
    const struct icd_resource *gx_sec = (db->found & (1u << ICD_GMXC)) ? &db->r[ICD_GMXC] : &db->r[ICD_MX];
    unsigned gpu_levels = IHF_GPU_LEVELS;
    int e = arc_votes(&db->r[ICD_GFX], gx_sec, ihf_gpu_levels, gpu_levels, t->gx, &t->failed_level);
    if (e == -2 && t->failed_level) {
        unsigned fit = 0;
        while (fit < gpu_levels && ihf_gpu_levels[fit].level < (unsigned)t->failed_level) ++fit;
        if (fit >= 2) {gpu_levels = fit; e = arc_votes(&db->r[ICD_GFX], gx_sec, ihf_gpu_levels, gpu_levels, t->gx, &t->failed_level);}
    }
    if (e) return t->status = e == -2 ? IHF_GFX_LEVEL : IHF_GX_SECONDARY;
    e = arc_votes(&db->r[ICD_CX], &db->r[ICD_MX], ihf_gmu_levels, IHF_GMU_LEVELS, t->cx, &t->failed_level);
    if (e) return t->status = e == -2 ? IHF_CX_LEVEL : IHF_CX_SECONDARY;
    const struct icd_resource *mx = &db->r[ICD_MX];
    unsigned mn = mx->aux_bytes / 2;
    if (!mn) return t->status = IHF_MX_LEVEL;
    t->dep[0] = 0xffffffffu;
    for (unsigned i = 1; i < gpu_levels; ++i) {
        unsigned j, index = 0;
        for (j = 0; j < mn; ++j) if (u16(mx->aux + 2 * j) >= ihf_gpu_levels[i].level) {index = j; break;}
        if (j == mn) {t->failed_level = ihf_gpu_levels[i].level; return t->status = IHF_MX_LEVEL;}
        t->dep[i] = (0x3fffu << 14) | index << 8 | 0xff;
    }
    static const unsigned names[IHF_BCMS] = {ICD_SH0, ICD_MC0, ICD_ACV};
    static const uint32_t buswidth[IHF_BCMS] = {16, 4, 0};
    for (unsigned b = 0; b < IHF_BCMS; ++b) {
        const struct icd_resource *r = &db->r[names[b]];
        if (!r->aux || r->aux_bytes < 8 || !u32(r->aux)) return t->status = IHF_BCM_AUX;
        t->bcm_unit[b] = u32(r->aux); t->bcm_width[b] = u16(r->aux + 4); t->bcm_vcd[b] = r->aux[6];
    }
    for (unsigned i = 0; i < IHF_BWS; ++i) {
        for (unsigned b = 0; b < IHF_BCMS; ++b) {
            unsigned commit = b == IHF_BCMS - 1 || t->bcm_vcd[b] != t->bcm_vcd[b + 1];
            if (!ihf_bw_kbps[i]) {t->ib[i][b] = IHF_BCM_CMD(commit, 0, 0, 0); continue;}
            if (b == 2) {t->ib[i][b] = IHF_BCM_CMD(commit, 1, 0, 1u << 2); continue;}
            uint64_t peak = (uint64_t)ihf_bw_kbps[i] * t->bcm_width[b] / buswidth[b];
            peak = peak * 1000 / t->bcm_unit[b];
            uint32_t vote = peak < 1 ? 1 : peak > 0x3fff ? 0x3fff : (uint32_t)peak;
            t->ib[i][b] = IHF_BCM_CMD(commit, 1, vote, vote);
        }
    }
    uint32_t *p = t->perf;
    *p++ = 0; *p++ = IHF_TABLE_GPU_PERF;
    *p++ = gpu_levels; *p++ = 3;
    for (unsigned i = 0; i < gpu_levels; ++i) {*p++ = t->gx[i]; *p++ = t->dep[i]; *p++ = ihf_gpu_levels[i].khz;}
    *p++ = IHF_GMU_LEVELS; *p++ = 2;
    for (unsigned i = 0; i < IHF_GMU_LEVELS; ++i) {*p++ = t->cx[i]; *p++ = ihf_gmu_levels[i].khz;}
    uint32_t *w = t->bw;
    w[0] = IHF_BWS; w[1] = 1; w[2] = IHF_BCMS;
    w[3] = 1;
    for (unsigned b = 0; b < IHF_BCMS; ++b) if (t->ib[0][b] & (1u << 30)) w[4] |= 1u << b;
    w[5] = db->r[ICD_CN0].address;
    w[11] = IHF_BCM_CMD(1, 0, 0, 0);
    w[17] = IHF_BCM_CMD(1, 1, 0, 1);
    for (unsigned b = 0; b < IHF_BCMS; ++b) w[23 + b] = db->r[names[b]].address;
    for (unsigned i = 0; i < IHF_BWS; ++i) for (unsigned b = 0; b < IHF_BCMS; ++b) w[31 + 8 * i + b] = t->ib[i][b];
    t->perf_index = gpu_levels - 1;
    t->bw_index = ihf_gpu_levels[gpu_levels - 1].bw;
    return t->status = IHF_OK;
}
